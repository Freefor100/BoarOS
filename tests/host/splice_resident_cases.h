/* Included by file_io_concurrency.c to use its ext4, pipe and user MM fixture. */
static void splice_resident_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    const size_t p=BOAROS_PAGE_SIZE;
    struct kernel_files files={0};
    struct kernel_pipe *pipe=NULL;
    struct kernel_open_file_description *source=NULL,*reader=NULL,*writer=NULL;
    int error;
    int64_t result;
    size_t done;
    unsigned char *data=malloc(3*p+29);
    assert(data);
    for (size_t i=0;i<3*p+29;i++) data[i]=(unsigned char)((i*17+i/p*23)^i>>9);
    assert(!kernel_open_file_create_mode(heap,mount,"/splice-source",0600,&source,&error)&&!error);
    source->open_flags=2;assert(!kernel_vfs_file_acquire_write(&source->file));
    assert(!kernel_vfs_pwrite(&source->file,0,data,3*p+29,&done)&&done==3*p+29);
    assert(!kernel_vfs_sync(&source->file,0,&source->observed_writeback_error));
    struct kernel_page_cache *cache=kernel_open_file_page_cache(source);
    const struct kernel_vfs_file *file=&source->file;
    struct kernel_open_file_description *owned=source;
    assert(!kernel_files_create(&files,heap)&&!kernel_pipe_create(heap,&pipe));
    assert(!kernel_open_file_create_pipe(heap,pipe,KERNEL_PIPE_ENDPOINT_READ,0,&reader) &&
        !kernel_open_file_create_pipe(heap,pipe,KERNEL_PIPE_ENDPOINT_WRITE,0,&writer));
    assert(!kernel_files_install_new_owned_at(&files,0,0,&reader) &&
        !kernel_files_install_new_owned_at(&files,1,0,&writer) &&
        !kernel_files_install_new_owned_at(&files,2,0,&owned));
    assert(kernel_pipe_capacity(pipe,1031,4*p)==4*p);

    /* Reserve one slot with unrelated bytes; the unaligned transfer can
     * lend only three more pages, regardless of the larger byte count. */
    struct kernel_pipe_result written;
    assert(!kernel_pipe_write_buffer(pipe,"X",1,1,&written)&&written.bytes==1);
    int64_t offset=13;
    assert(!kernel_copy_to_user(&mm,0x200080,&offset,sizeof(offset),&done)&&done==sizeof(offset));
    struct kernel_page_cache_statistics before,after;
    kernel_page_cache_get_statistics(cache,&before);
    assert(!kernel_files_splice(&files,&mm,2,0x200080,1,0,4*p,2,&result)&&result==3*p-13);
    kernel_page_cache_get_statistics(cache,&after);
    assert(after.hits==before.hits+3&&after.misses==before.misses);
    assert(kernel_open_file_offset(source)==0);
    assert(!kernel_copy_from_user(&mm,&offset,0x200080,sizeof(offset),&done)&&offset==3*p);
    assert(!kernel_files_splice(&files,&mm,2,0x200080,1,0,p,2,&result)&&result==-KERNEL_EAGAIN);
    assert(!kernel_copy_from_user(&mm,&offset,0x200080,sizeof(offset),&done)&&offset==3*p);

    struct kernel_pipe_read_borrow borrow={0};
    assert(kernel_pipe_read_begin(pipe,4*p,1,&borrow)==3*p-12);
    const void *fragment;
    size_t length;
    kernel_pipe_read_fragment(&borrow,0,&fragment,&length);
    assert(length==1&&*(const char *)fragment=='X');
    for (unsigned i=0;i<3;i++) {
        uint64_t physical;
        void *mapped;
        size_t valid,start=i?0:13;
        assert(!kernel_open_file_lookup_page(source,i,&physical,&valid)&&valid==p);
        assert(!physical_page_map_owned(heap->page_allocator,physical,&mapped));
        kernel_pipe_read_fragment(&borrow,i?1+i*p-13:1,&fragment,&length);
        assert(fragment==(unsigned char *)mapped+start&&length==p-start);
        assert(!memcmp(fragment,data+i*p+start,length));
        assert(!physical_page_release(heap->page_allocator,physical));
    }
    kernel_pipe_read_finish(&borrow,3*p-12);

    /* Populate the first and third pages of a cold range, leaving a gap.
     * The middle page must be materialized by the ordinary demand read. */
    kernel_page_cache_drop_clean(cache);
    for (unsigned i=0;i<3;i+=2) {
        uint64_t physical;
        size_t valid;
        assert(!kernel_page_cache_get(cache,file,i,&physical,&valid)&&valid==p);
        assert(!physical_page_release(heap->page_allocator,physical));
    }
    assert(!kernel_page_cache_resident(cache,file,1));
    assert(!kernel_files_splice(&files,&mm,2,0,1,0,2*p,2,&result)&&result==2*p);
    assert(kernel_open_file_offset(source)==2*p);
    assert(kernel_pipe_read_begin(pipe,4*p,1,&borrow)==2*p);
    for (unsigned i=0;i<2;i++) {
        kernel_pipe_read_fragment(&borrow,i*p,&fragment,&length);
        assert(length==p&&!memcmp(fragment,data+i*p,p));
    }
    kernel_pipe_read_finish(&borrow,2*p);

    /* Respect a partial EOF, preserve the already queued full-page bytes
     * across truncate, and observe the new EOF on the next transfer. */
    assert(!kernel_files_splice(&files,&mm,2,0,1,0,4*p,2,&result)&&result==p+29);
    assert(kernel_open_file_offset(source)==3*p+29);
    assert(!kernel_vfs_ftruncate(&source->file,0));
    assert(kernel_pipe_read_begin(pipe,4*p,1,&borrow)==p+29);
    kernel_pipe_read_fragment(&borrow,0,&fragment,&length);
    assert(length==p&&!memcmp(fragment,data+2*p,p));
    kernel_pipe_read_finish(&borrow,p+29);
    assert(!kernel_files_splice(&files,&mm,2,0,1,0,4*p,2,&result)&&!result);
    assert(kernel_open_file_offset(source)==3*p+29);
    assert(!kernel_files_close(&files,0,&result)&&!result);
    assert(!kernel_files_splice(&files,&mm,2,0,1,0,4*p,2,&result)&&result==-KERNEL_EPIPE);
    assert(kernel_open_file_offset(source)==3*p+29);

    assert(!kernel_files_release(&files));
    free(data);
    puts("PASS splice file to pipe: resident page identity, slot bound, offset, cold gap, EOF, truncate and closed reader");
}
