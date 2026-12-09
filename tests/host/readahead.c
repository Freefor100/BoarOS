#define main original_file_io_main
#include "file_io_concurrency.c"
#undef main

static unsigned char contents[100*BOAROS_PAGE_SIZE+37];
static unsigned reject_cluster, cluster_entered, release_cluster;
static unsigned pause_preparation, preparation_entered, resume_preparation;

enum physical_page_status __real_physical_page_try_contiguous(
    struct physical_page_allocator *, unsigned, uint64_t *);

enum physical_page_status __wrap_physical_page_try_contiguous(
    struct physical_page_allocator *allocator, unsigned order, uint64_t *physical)
{
    enum physical_page_status result=__real_physical_page_try_contiguous(allocator,order,physical);
    if (!result && __atomic_exchange_n(&pause_preparation,0,__ATOMIC_ACQ_REL)) {
        __atomic_store_n(&preparation_entered,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&resume_preparation,__ATOMIC_ACQUIRE)) sched_yield();
    }
    return result;
}

void kernel_cgroup_put(struct kernel_cgroup *group)
{
    assert(!group);
}

static enum kernel_block_status read_with_cluster_failure(
    void *context,uint64_t offset,void *data,size_t size)
{
    if (__atomic_exchange_n(&reject_cluster,0,__ATOMIC_ACQ_REL)) {
        __atomic_store_n(&cluster_entered,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&release_cluster,__ATOMIC_ACQUIRE)) sched_yield();
        return KERNEL_BLOCK_STATUS_IO;
    }
    return read_image(context,offset,data,size);
}

static struct kernel_page_cache_statistics readahead_stats(struct kernel_page_cache *cache)
{
    struct kernel_page_cache_statistics stats;
    kernel_page_cache_get_statistics(cache,&stats);
    return stats;
}

static void read_bytes(struct kernel_open_file_description *file,uint64_t offset,size_t size)
{
    unsigned char bytes[4096];size_t copied=0;
    assert(size<=sizeof(bytes) && offset+size<=sizeof(contents));
    assert(!kernel_open_file_pread(file,offset,bytes,size,&copied) && copied==size);
    assert(!memcmp(bytes,contents+offset,size));
}

static void cold_stream(struct kernel_open_file_description *file,struct kernel_page_cache *cache)
{
    assert(!kernel_open_file_seek(file,0));
    kernel_page_cache_stop_worker(cache);
    assert(!kernel_page_cache_invalidate_node(cache,kernel_open_file_node(file)));
    assert(!kernel_page_cache_start_worker(cache));
}

static void wait_prediction(struct kernel_page_cache *cache,uint64_t completed)
{
    uint64_t deadline=kernel_time_monotonic_ns()+UINT64_C(2000000000);
    while(readahead_stats(cache).readahead_completed<completed && kernel_time_monotonic_ns()<deadline)
        sched_yield();
    assert(readahead_stats(cache).readahead_completed==completed);
}

static void cached_page(struct kernel_open_file_description *file,uint64_t index)
{
    uint64_t physical;size_t valid;
    assert(!kernel_open_file_lookup_page(file,index,&physical,&valid) && valid==BOAROS_PAGE_SIZE);
    assert(!memcmp(access_page(physical),contents+index*BOAROS_PAGE_SIZE,valid));
    assert(!physical_page_release(file->heap->page_allocator,physical));
}

static void positioned_read_ahead(struct kernel_open_file_description *file,
    struct kernel_page_cache *cache)
{
    cold_stream(file,cache);
    for (uint64_t page = 10; page <= 20; page += 10) {
        uint64_t offset = page * BOAROS_PAGE_SIZE;
        assert(!kernel_open_file_positioned_read_ahead(file,offset,256));
        assert(!kernel_open_file_positioned_read_ahead(file,offset+32,65536));
    }
    assert(kernel_open_file_positioned_read_ahead(file,30*BOAROS_PAGE_SIZE,256));
    struct kernel_page_cache_read_page demand;
    assert(!kernel_page_cache_get_forward_page(cache,&file->file,30,&demand,
        KERNEL_PAGE_CACHE_FAULT_READ_AHEAD));
    kernel_page_cache_put_batch(cache,&demand,1);
    cached_page(file,31);
    puts("PASS repeated positioned header reads train a bounded forward load");
}

static void initial_read_ahead(struct kernel_open_file_description *file,
    struct kernel_page_cache *cache)
{
    struct kernel_page_cache_read_page demand;
    uint64_t physical;
    size_t valid;
    cold_stream(file,cache);
    assert(!kernel_page_cache_get_forward_page(cache,&file->file,0,&demand,
        KERNEL_PAGE_CACHE_READ_INITIAL_AHEAD));
    kernel_page_cache_put_batch(cache,&demand,1);
    cached_page(file,3);
    assert(kernel_open_file_lookup_page(file,4,&physical,&valid)==KERNEL_PAGE_CACHE_STATUS_NOT_FOUND);
    cold_stream(file,cache);
    assert(!kernel_page_cache_get_forward_page(cache,&file->file,0,&demand,
        KERNEL_PAGE_CACHE_READ_INITIAL_TRAINED_AHEAD));
    kernel_page_cache_put_batch(cache,&demand,1);
    cached_page(file,KERNEL_PAGE_CACHE_INITIAL_READ_MAX-1U);
    assert(kernel_open_file_lookup_page(file,KERNEL_PAGE_CACHE_INITIAL_READ_MAX,&physical,&valid)==
        KERNEL_PAGE_CACHE_STATUS_NOT_FOUND);
    puts("PASS default and trained initial read respect their cache window bounds");
}

static void unaligned_stream(struct kernel_open_file_description *file,struct kernel_page_cache *cache,size_t chunk)
{
    cold_stream(file,cache);
    struct kernel_page_cache_statistics before=readahead_stats(cache),after;
    /* musl's buffered stream can retain this residue on every later read. */
    uint64_t offset=chunk-9;
    read_bytes(file,0,offset);
    while(offset+chunk<BOAROS_PAGE_SIZE) {
        read_bytes(file,offset,chunk);offset+=chunk;
    }
    assert(readahead_stats(cache).readahead_queued==before.readahead_queued);
    read_bytes(file,offset,chunk);offset+=chunk;
    after=readahead_stats(cache);
    assert(after.readahead_queued==before.readahead_queued+1);
    wait_prediction(cache,before.readahead_completed+1);
    const unsigned initial=BOAROS_PAGE_CACHE_READAHEAD_PAGES<16384U/BOAROS_PAGE_SIZE?
        BOAROS_PAGE_CACHE_READAHEAD_PAGES:16384U/BOAROS_PAGE_SIZE;
    cached_page(file,2);cached_page(file,1+initial);
    uint64_t predicted_end=2+initial;unsigned window=initial;
    for(unsigned round=0;round<2;round++) {
        before=readahead_stats(cache);
        while(offset+chunk<=(predicted_end-1)*BOAROS_PAGE_SIZE) {
            read_bytes(file,offset,chunk);offset+=chunk;
            assert(readahead_stats(cache).readahead_queued==before.readahead_queued);
        }
        read_bytes(file,offset,chunk);offset+=chunk;
        assert(readahead_stats(cache).readahead_queued==before.readahead_queued+1);
        wait_prediction(cache,before.readahead_completed+1);
        window*=2;
        if(window>BOAROS_PAGE_CACHE_READAHEAD_PAGES)window=BOAROS_PAGE_CACHE_READAHEAD_PAGES;
        cached_page(file,predicted_end);
        predicted_end+=window;
        cached_page(file,predicted_end-1);
    }
    assert(offset%chunk==chunk-9);
    printf("PASS unaligned %zu-byte stream: first prediction and two window advances, no duplicate jobs\n",chunk);
}

static void prediction_boundaries(struct kernel_open_file_description *file,struct kernel_page_cache *cache)
{
    cold_stream(file,cache);
    struct kernel_page_cache_statistics before=readahead_stats(cache);
    read_bytes(file,0,1);read_bytes(file,1,1);
    assert(readahead_stats(cache).readahead_queued==before.readahead_queued);
    puts("PASS two one-byte header reads do not prefetch a page");

    for(uint64_t offset=2;offset<BOAROS_PAGE_SIZE;) {
        size_t count=BOAROS_PAGE_SIZE-offset;
        if(count>4096)count=4096;
        read_bytes(file,offset,count);offset+=count;
    }
    assert(file->readahead_cookie);
    int64_t position_result;
    assert(!kernel_open_file_try_seek_regular(file, BOAROS_PAGE_SIZE, false, &position_result));
    assert(!kernel_open_file_try_seek_regular(file, 1, true, &position_result));
    assert(!kernel_open_file_offset(file) && file->readahead_cookie);
    kernel_open_file_read_begin(file,0);
    assert(!file->readahead_cookie && !file->read_sequential);
    read_bytes(file,0,1);
    {
        KERNEL_LOCK_SCOPE(position);
        kernel_mutex_lock(&file->offset_lock, &position);
        assert(!kernel_open_file_try_seek_regular(file, BOAROS_PAGE_SIZE, false, &position_result));
        assert(!kernel_open_file_offset(file));
    }
    assert(kernel_open_file_try_seek_regular(file, BOAROS_PAGE_SIZE, false, &position_result) &&
           position_result == BOAROS_PAGE_SIZE &&
           kernel_open_file_offset(file) == BOAROS_PAGE_SIZE &&
           !file->read_sequential && !file->read_end);
    assert(kernel_open_file_try_seek_regular(file, -1, true, &position_result) &&
           position_result == BOAROS_PAGE_SIZE - 1);
    assert(kernel_open_file_try_seek_regular(file, INT64_MAX, true, &position_result) &&
           position_result == -KERNEL_EINVAL &&
           kernel_open_file_offset(file) == BOAROS_PAGE_SIZE - 1);
    puts("PASS nonsequential begin and seek cancel the current prediction");

    cold_stream(file,cache);
    before=readahead_stats(cache);
    uint64_t start=sizeof(contents)-BOAROS_PAGE_SIZE-50;
    for(size_t left=BOAROS_PAGE_SIZE;left;) {
        size_t count=left<4096?left:4096;
        read_bytes(file,start,count);start+=count;left-=count;
    }
    unsigned char tail[64];size_t copied=0;
    assert(!kernel_open_file_pread(file,start,tail,sizeof(tail),&copied) && copied==50);
    assert(!memcmp(tail,contents+start,copied));
    assert(!kernel_open_file_pread(file,sizeof(contents),tail,sizeof(tail),&copied) && !copied);
    assert(readahead_stats(cache).readahead_queued==before.readahead_queued);
    puts("PASS completed EOF prefix does not queue beyond the last file page");
}

static void demand_window_and_error_prefix(struct kernel_open_file_description *file,struct kernel_page_cache *cache)
{
    static unsigned char bytes[65536];
    cold_stream(file,cache);
    read_bytes(file,0,1015);
    for(uint64_t offset=1015;offset<BOAROS_PAGE_SIZE;) {
        size_t count=BOAROS_PAGE_SIZE-offset;
        if(count>4096)count=4096;
        read_bytes(file,offset,count);offset+=count;
    }
    struct kernel_page_cache_statistics before=readahead_stats(cache);
    wait_prediction(cache,before.readahead_queued);
    size_t copied=0;
    assert(!kernel_open_file_pread(file,BOAROS_PAGE_SIZE,bytes,sizeof(bytes),&copied) && copied==sizeof(bytes));
    assert(!memcmp(bytes,contents+BOAROS_PAGE_SIZE,copied));
    assert(file->read_sequential && file->read_end==BOAROS_PAGE_SIZE+copied && !file->readahead_cookie);
    assert(readahead_stats(cache).readahead_queued==before.readahead_queued);
    puts("PASS first 64 KiB demand batch records progress without speculative I/O");

    cold_stream(file,cache);
    kernel_page_cache_stop_worker(cache);
    read_bytes(file,0,1015);
    before=readahead_stats(cache);fail_memlock_read=1;
    assert(kernel_open_file_pread(file,1015,bytes,BOAROS_PAGE_SIZE,&copied)==-KERNEL_EIO);
    assert(copied==BOAROS_PAGE_SIZE-1015 && !memcmp(bytes,contents+1015,copied));
    assert(file->read_end==BOAROS_PAGE_SIZE && file->read_sequential && !file->readahead_cookie);
    assert(kernel_open_file_pread(file,BOAROS_PAGE_SIZE,bytes,4096,&copied)==-KERNEL_EIO && !copied);
    assert(file->read_end==BOAROS_PAGE_SIZE);
    fail_memlock_read=0;
    read_bytes(file,BOAROS_PAGE_SIZE,4096);
    assert(readahead_stats(cache).readahead_queued==before.readahead_queued);
    puts("PASS read error preserves only the completed prefix; stopped worker accepts no prediction");
}

struct wide_read {
    struct kernel_open_file_description *file;
    uint64_t offset;
};

static void *read_during_prefetch(void *context)
{
    const struct wide_read *call=context;
    mm_test_attach(3);
    mm_test_activate_task();
    read_bytes(call->file,call->offset,4096);
    mm_test_finish();
    return NULL;
}

static void wide_stream(struct kernel_open_file_description *file,struct kernel_page_cache *cache)
{
    static unsigned char bytes[65536];
    const uint64_t start=BOAROS_PAGE_SIZE/2;
    const unsigned first=2*sizeof(bytes)/BOAROS_PAGE_SIZE+1;
    const unsigned predicted=KERNEL_PAGE_CACHE_STREAM_PAGES/2;
    cold_stream(file,cache);
    struct kernel_page_cache_statistics before=readahead_stats(cache);
    for (unsigned i=0;i<2;i++) {
        size_t copied=0;
        uint64_t offset=start+i*sizeof(bytes);
        assert(!kernel_open_file_pread(file,offset,bytes,sizeof(bytes),&copied));
        assert(copied==sizeof(bytes) && !memcmp(bytes,contents+offset,copied));
    }
    wait_prediction(cache,before.readahead_completed+1);
    struct kernel_page_cache_statistics after=readahead_stats(cache);
    assert(after.readahead_batches==before.readahead_batches+1);
    assert(after.readahead_loaded==before.readahead_loaded+predicted);
    cached_page(file,first);
    cached_page(file,first+predicted-1);
    for (unsigned i=0;i+1<predicted*BOAROS_PAGE_SIZE/sizeof(bytes);i++) {
        uint64_t offset=start+(2U+i)*sizeof(bytes);
        size_t copied=0;
        assert(!kernel_open_file_pread(file,offset,bytes,sizeof(bytes),&copied));
        assert(copied==sizeof(bytes) && !memcmp(bytes,contents+offset,copied));
    }
    wait_prediction(cache,before.readahead_completed+2);
    assert(file->read_end<(uint64_t)(first+predicted)*BOAROS_PAGE_SIZE);
    cached_page(file,first+predicted);
    puts("PASS sequential continuation begins before consuming the last covered read");

#if BOAROS_PAGE_SIZE == 4096
    /* A demand producer may already have filled the start of a wide window. */
    cold_stream(file,cache);
    static unsigned char prefix[32*BOAROS_PAGE_SIZE];
    size_t copied;
    assert(!kernel_open_file_pread(file,0,prefix,sizeof(prefix),&copied) && copied==sizeof(prefix));
    before=readahead_stats(cache);
    assert(kernel_page_cache_readahead(cache,kernel_open_file_node(file),0,100,0,0).cookie);
    wait_prediction(cache,before.readahead_completed+1);
    after=readahead_stats(cache);
    assert(after.readahead_batches==before.readahead_batches+1);
    assert(after.readahead_loaded==before.readahead_loaded+68);
    for (unsigned i=0;i<100;i++) cached_page(file,i);
    puts("PASS shared cached prefix keeps a contiguous speculative suffix");
#endif

    cold_stream(file,cache);
    before=readahead_stats(cache);
    __atomic_store_n(&cluster_entered,0,__ATOMIC_RELAXED);
    __atomic_store_n(&release_cluster,0,__ATOMIC_RELAXED);
    __atomic_store_n(&reject_cluster,1,__ATOMIC_RELEASE);
    assert(kernel_page_cache_readahead(cache,kernel_open_file_node(file),first,predicted,0,0).cookie);
    uint64_t deadline=kernel_time_monotonic_ns()+UINT64_C(2000000000);
    while (!__atomic_load_n(&cluster_entered,__ATOMIC_ACQUIRE) && kernel_time_monotonic_ns()<deadline)
        sched_yield();
    assert(__atomic_load_n(&cluster_entered,__ATOMIC_ACQUIRE));

    struct kernel_page_cache_concurrency_state state;
    kernel_page_cache_get_concurrency_state(cache,&state);
    uint64_t producer=state.entry_borrows;
    struct wide_read read={file,(uint64_t)first*BOAROS_PAGE_SIZE};
    pthread_t demand;
    assert(!pthread_create(&demand,NULL,read_during_prefetch,&read));
    deadline=kernel_time_monotonic_ns()+UINT64_C(2000000000);
    do {
        kernel_page_cache_get_concurrency_state(cache,&state);
        if (state.entry_borrows>producer) break;
        sched_yield();
    } while (kernel_time_monotonic_ns()<deadline);
    assert(state.entry_borrows>producer);
    __atomic_store_n(&release_cluster,1,__ATOMIC_RELEASE);
    assert(!pthread_join(demand,NULL));
    wait_prediction(cache,before.readahead_completed+1);
    after=readahead_stats(cache);
    assert(after.readahead_failed==before.readahead_failed+predicted);
    assert(after.readahead_loaded==before.readahead_loaded);
    puts("PASS an active demand retries after its clustered prefetch fails");

    cold_stream(file,cache);
    before=readahead_stats(cache);
    __atomic_store_n(&cluster_entered,0,__ATOMIC_RELAXED);
    __atomic_store_n(&release_cluster,0,__ATOMIC_RELAXED);
    __atomic_store_n(&reject_cluster,1,__ATOMIC_RELEASE);
    struct kernel_vfs_node *node=kernel_open_file_node(file);
    struct kernel_page_cache_prediction head=kernel_page_cache_readahead(cache,node,first,predicted,0,0);
    assert(head.cookie);
    deadline=kernel_time_monotonic_ns()+UINT64_C(2000000000);
    while (!__atomic_load_n(&cluster_entered,__ATOMIC_ACQUIRE) && kernel_time_monotonic_ns()<deadline)
        sched_yield();
    assert(__atomic_load_n(&cluster_entered,__ATOMIC_ACQUIRE));
    struct kernel_page_cache_prediction tail=kernel_page_cache_readahead(cache,node,head.end,predicted,head.cookie,0);
    assert(tail.cookie==head.cookie && tail.end>head.end);
    assert(readahead_stats(cache).readahead_queued==before.readahead_queued+2);
    kernel_page_cache_cancel_readahead(cache,head.cookie);
    __atomic_store_n(&release_cluster,1,__ATOMIC_RELEASE);
    wait_prediction(cache,before.readahead_completed+2);
    uint64_t physical;
    size_t valid;
    assert(kernel_open_file_lookup_page(file,head.end,&physical,&valid)==KERNEL_PAGE_CACHE_STATUS_NOT_FOUND);
    assert(readahead_stats(cache).readahead_cancelled==before.readahead_cancelled+2);
    puts("PASS one cancellation retires the active window and its queued continuation");
}

static void demand_during_preparation(struct kernel_open_file_description *file,
    struct kernel_page_cache *cache)
{
    cold_stream(file,cache);
    const unsigned pages=KERNEL_PAGE_CACHE_STREAM_PAGES<88 ? KERNEL_PAGE_CACHE_STREAM_PAGES : 88;
    static unsigned char buffer[65536];
    const unsigned prefix=sizeof(buffer)/BOAROS_PAGE_SIZE;
    struct kernel_page_cache_statistics before=readahead_stats(cache);
    __atomic_store_n(&pause_preparation,1,__ATOMIC_RELEASE);
    assert(kernel_page_cache_readahead(cache,kernel_open_file_node(file),0,pages,0,0).cookie);
    uint64_t deadline=kernel_time_monotonic_ns()+UINT64_C(2000000000);
    while (!__atomic_load_n(&preparation_entered,__ATOMIC_ACQUIRE) &&
           kernel_time_monotonic_ns()<deadline) sched_yield();
    assert(__atomic_load_n(&preparation_entered,__ATOMIC_ACQUIRE));

    size_t copied=0;
    assert(!kernel_open_file_pread(file,0,buffer,sizeof(buffer),&copied));
    assert(copied==sizeof(buffer) && !memcmp(buffer,contents,copied));

    /* This window is queued behind the worker paused in the first one.
     * Demand can fill its remaining pages before the worker resumes. */
    uint64_t queued=pages;
    struct kernel_vfs_node *node=kernel_open_file_node(file);
    struct kernel_page_cache_prediction next=kernel_page_cache_readahead(cache,node,queued,4,0,0);
    assert(next.cookie && next.end==queued+4U);
    struct kernel_page_cache_read_page demand;
    assert(!kernel_page_cache_get_forward_page(cache,&file->file,queued,&demand,
        KERNEL_PAGE_CACHE_READ_QUEUED_AHEAD));
    assert(demand.valid_bytes==BOAROS_PAGE_SIZE &&
        !memcmp(kernel_page_cache_read_data(&demand),contents+queued*BOAROS_PAGE_SIZE,demand.valid_bytes));
    kernel_page_cache_put_batch(cache,&demand,1);
    cached_page(file,queued+3U);
    assert(!kernel_page_cache_resident(cache,&file->file,queued+4U));
    struct kernel_page_cache_prediction same=kernel_page_cache_readahead(cache,node,
        next.end,4,next.cookie,next.end-1);
    assert(same.cookie==next.cookie && same.end==next.end);
    struct kernel_page_cache_prediction advance=kernel_page_cache_readahead(cache,node,
        next.end,4,next.cookie,next.end);
    assert(advance.cookie==next.cookie && advance.end==next.end+4U);
    uint64_t eof=(sizeof(contents)+BOAROS_PAGE_MASK)>>BOAROS_PAGE_SHIFT;
    struct kernel_page_cache_prediction empty=kernel_page_cache_readahead(cache,node,
        eof,4,next.cookie,advance.end-1);
    assert(!empty.cookie && !empty.end);

    __atomic_store_n(&resume_preparation,1,__ATOMIC_RELEASE);
    wait_prediction(cache,before.readahead_completed+2);

    struct kernel_page_cache_statistics after=readahead_stats(cache);
    assert(after.readahead_batches==before.readahead_batches+2);
    assert(after.readahead_loaded==before.readahead_loaded+pages-prefix+4U);
    assert(after.readahead_cancelled==before.readahead_cancelled);
    for (unsigned i=0;i<pages;i++) cached_page(file,i);
    cached_page(file,advance.end-1);
    puts("PASS concurrent demand preserves the prepared readahead suffix");
    puts("PASS demand fills a queued window while the readahead worker is occupied");
    puts("PASS consumed prefetch window moves to its successor in the same queue slot");
}

static void forward_seek_prediction(struct kernel_open_file_description *file,struct kernel_page_cache *cache)
{
    cold_stream(file,cache);
    struct kernel_page_cache_statistics before=readahead_stats(cache);
    read_bytes(file,0,1);
    {
        KERNEL_LOCK_SCOPE(position);
        kernel_mutex_lock(&file->offset_lock,&position);
        assert(!kernel_open_file_seek_relative(file,BOAROS_PAGE_SIZE));
    }
    read_bytes(file,BOAROS_PAGE_SIZE,1);
    if (BOAROS_PAGE_SIZE!=4096U) {
        assert(readahead_stats(cache).readahead_queued==before.readahead_queued);
        puts("PASS relative seek on larger cache pages follows demand reads");
        return;
    }
    assert(readahead_stats(cache).readahead_queued==before.readahead_queued+1);
    wait_prediction(cache,before.readahead_completed+1);
    cached_page(file,2);
    {
        KERNEL_LOCK_SCOPE(position);
        kernel_mutex_lock(&file->offset_lock,&position);
        assert(!kernel_open_file_seek_relative(file,0));
    }
    assert(!file->read_sequential && !file->readahead_cookie);
    puts("PASS small forward seek retains the read stream; backward seek cancels it");
}

static void explicit_window(struct kernel_open_file_description *file,struct kernel_page_cache *cache)
{
    const unsigned pages=BOAROS_PAGE_CACHE_READAHEAD_PAGES+2U;
    cold_stream(file,cache);
    struct kernel_page_cache_statistics before=readahead_stats(cache);
    assert(!kernel_open_file_advise(file,0,pages*BOAROS_PAGE_SIZE,3,1));
    assert(!kernel_open_file_advise(file,1,pages*BOAROS_PAGE_SIZE-1,3,0));
    assert(readahead_stats(cache).readahead_loaded==before.readahead_loaded+pages);
    for (unsigned i=0;i<pages;i++) cached_page(file,i);
    assert(!kernel_open_file_offset(file));
    puts("PASS explicit advice prepares a larger window once and preserves the file offset");
}

int main(int argc,char **argv)
{
    assert(argc==2);setvbuf(stdout,NULL,_IONBF,0);mm_test_attach(0);mm_test_activate_task();
    struct physical_page_allocator pages={0},backend_pages={0};struct kernel_heap heap={0},backend_heap={0};
    initialize(&pages,&heap,arena,sizeof(arena));initialize(&backend_pages,&backend_heap,backend,sizeof(backend));
    uint64_t available=physical_page_available(&pages),backend_available=physical_page_available(&backend_pages);
    image=open(argv[1],O_RDWR);assert(image>=0);struct stat info;assert(!fstat(image,&info));
    struct kernel_page_cache cache={0};assert(!kernel_page_cache_init(&cache,&heap,&pages));
    struct kernel_block_device disk={.read=read_with_cluster_failure,.write=write_image,.flush=flush_image,.capacity_bytes=info.st_size,.logical_block_size=512,.cache_mode=KERNEL_BLOCK_CACHE_WRITEBACK};
    assert(!kernel_block_register(&disk,KERNEL_BLOCK_DEVICE_NUMBER(107)));
    struct kernel_vfs_mount mount={0};assert(!kernel_vfs_mount_ext4(&mount,&disk,&backend_heap,&cache,0));
    assert(!kernel_vfs_start_journal_worker(&mount));
    struct kernel_open_file_description *file=NULL;int error=0;
    assert(!kernel_open_file_create_mode(&heap,&mount,"/unaligned-stream",0600,&file,&error) && !error);
    for(size_t i=0;i<sizeof(contents);i++)contents[i]=(unsigned char)(i/BOAROS_PAGE_SIZE+1);
    size_t copied=0;assert(!kernel_vfs_pwrite(&file->file,0,contents,sizeof(contents),&copied) && copied==sizeof(contents));
    uint64_t observed=0;assert(!kernel_vfs_sync(&file->file,0,&observed));
    unaligned_stream(file,&cache,1024);unaligned_stream(file,&cache,4096);
    prediction_boundaries(file,&cache);
    demand_window_and_error_prefix(file,&cache);
    wide_stream(file,&cache);
    demand_during_preparation(file,&cache);
    forward_seek_prediction(file,&cache);
    positioned_read_ahead(file,&cache);
    initial_read_ahead(file,&cache);
    explicit_window(file,&cache);
    kernel_page_cache_stop_worker(&cache);
    assert(!kernel_open_file_release(&file) && !kernel_vfs_unmount(&mount));
    assert(!kernel_page_cache_destroy(&cache) && !kernel_block_unregister(&disk));
    mm_test_finish();
    assert(physical_page_available(&pages)==available && physical_page_available(&backend_pages)==backend_available);
    assert(!close(image));puts("PASS readahead owners returned");return 0;
}
