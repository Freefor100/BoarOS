/* Public reads through actual inode mapping, cache and blockdev code. */
#include "block_fault.h"
#include <ext4.h>
#include <ext4_fs.h>
#include <ext4_errno.h>
#include <ext4_blockdev.h>
#include <ext4_inode.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#define CHECK(x) do { if(!(x)){fprintf(stderr,"batch-read:%d: %s\n",__LINE__,#x);exit(1);} } while(0)
static struct fault_block disk;
static unsigned width, batches;
static uint64_t fail_sector=UINT64_MAX;
static uint64_t short_sector=UINT64_MAX;
static bool fail_pair_as_one_request;
static unsigned track_allocations, allocation_attempts;
static pthread_mutex_t hold_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hold_changed=PTHREAD_COND_INITIALIZER;
static unsigned read_held, release_read;
static _Thread_local unsigned hold_current;
static struct block_read_span *held_spans;
static unsigned held_count;
static const struct block_read_span *active_reads;
static unsigned active_count;
static uint32_t active_completed, file_completed;
static const struct file_read_completion *file_completion;
static int suppress_progress;
static const unsigned *observed_mount_depth;
static unsigned expected_mount_depth, observed_submissions;
static void observe_file_read(void *unused, unsigned index, const struct file_read_span *span)
{
    (void)unused;
    CHECK(!(file_completed & (UINT32_C(1) << index)));
    file_completed |= UINT32_C(1) << index;
    for (unsigned i = 0; i < active_count; i++) {
        uintptr_t a = (uintptr_t)span->buffer, b = (uintptr_t)active_reads[i].buffer;
        if (a < b ? b - a < span->size : a - b < active_reads[i].size)
            CHECK(active_completed & (UINT32_C(1) << i));
    }
    if (index == 7) CHECK(active_completed != (UINT32_C(1) << active_count) - 1);
}
void *__real_malloc(size_t);
void *__wrap_malloc(size_t size)
{
    if (track_allocations) {
        allocation_attempts++;
        if (track_allocations==2) return NULL;
    }
    return __real_malloc(size);
}
static int dev_open(struct ext4_blockdev *d){(void)d;return EOK;}
static int dev_read(struct ext4_blockdev *d,void *p,uint64_t b,uint32_t n)
{
    (void)d;
    if (b<=fail_sector && fail_sector-b<n) return EIO;
    return kernel_block_read_at(&disk.device,b*512,p,(size_t)n*512)==0 ? EOK : EIO;
}
static int dev_write(struct ext4_blockdev *d,const void *p,uint64_t b,uint32_t n)
{(void)d;(void)p;(void)b;(void)n;return EROFS;}
static int dev_batch(struct ext4_blockdev *d,struct block_read_span *s,unsigned n, const struct block_read_completion *completion)
{
    if (observed_mount_depth) {
        CHECK(*observed_mount_depth == expected_mount_depth);
        observed_submissions++;
    }
    batches++;if(n>width)width=n;int first=EOK;
    if (fail_pair_as_one_request && n==2 && s[1].offset/512==fail_sector) {
        s[0].status=s[1].status=EIO;
        return EIO;
    }
    if(hold_current){
        CHECK(pthread_mutex_lock(&hold_lock)==0);
        held_spans=s;held_count=n;read_held=1;
        CHECK(pthread_cond_broadcast(&hold_changed)==0);
        while(!release_read)CHECK(pthread_cond_wait(&hold_changed,&hold_lock)==0);
        CHECK(pthread_mutex_unlock(&hold_lock)==0);
    }
    if(file_completion){active_reads=s;active_count=n;active_completed=0;}
    for(unsigned k=n;k>0;k--){unsigned i=k-1;s[i].status= s[i].offset/512<=fail_sector && fail_sector-s[i].offset/512<s[i].size/512 ? EIO : dev_read(d,s[i].buffer,s[i].offset/512,s[i].size/512);if(!s[i].status)s[i].completed=s[i].offset/512==short_sector?s[i].size-512:s[i].size;if(!first)first=s[i].status;if(file_completion)active_completed|=UINT32_C(1)<<i;if(completion && !suppress_progress)completion->complete(completion->context,i,&s[i]);}
    if(file_completion){active_reads=NULL;active_count=0;}
    return first;
}
static struct file_read_workspace read_workspace;
static void enter_read_scope(void *context)
{ ++*(unsigned *)context; }
static void leave_read_scope(void *context)
{
    unsigned *depth=context;
    CHECK(*depth==1);
    --*depth;
}
static int read_batch(const ext4_file *f,struct file_read_span *s,unsigned n)
{return ext4_fpread_batch(f,s,n,n>1?&read_workspace:NULL,UINT64_MAX, file_completion, false);}
struct held_read {
    const ext4_file *file;
    struct file_read_span spans[2];
    struct file_read_workspace workspace;
    unsigned char bytes[2][4096];
    int result;
};
static void *read_while_held(void *arg)
{
    struct held_read *read=arg;hold_current=1;
    read->result=ext4_fpread_batch(read->file,read->spans,2,&read->workspace,UINT64_MAX, NULL, false);
    return NULL;
}
static unsigned char expected(size_t off){return off<8*4096 || off>=12*4096 ? 1+off/4096:0;}
static void clear(struct ext4_blockdev *d){ext4_bcache_cleanup(d->bc);width=batches=0;}
/* The inode table can issue its own prefetch batch after cache eviction.
 * Start counting data fragments after that metadata read completes. */
static void prepare_data_read(struct ext4_blockdev *d, const ext4_file *file)
{
    struct ext4_inode_ref ref;
    clear(d);
    CHECK(ext4_fs_get_inode_ref_read(d->fs,file->inode,&ref)==EOK);
    CHECK(ext4_fs_put_inode_ref(&ref)==EOK);
    width=batches=0;
}
struct directory_observation { unsigned entries; bool listed[120]; };
static int observe_directory(void *context,uint64_t offset,uint64_t next,
    uint32_t inode,uint8_t type,const char *name,size_t length)
{
    struct directory_observation *observation=context;
    CHECK(inode && next>offset);
    observation->entries++;
    if (length<=2 && name[0]=='.') return 1;
    CHECK(length==200 && type==EXT4_DE_REG_FILE && name[0]=='n');
    unsigned index=0;
    for (unsigned i=1;i<4;i++) {
        CHECK(name[i]>='0' && name[i]<='9');
        index=index*10U+(unsigned)(name[i]-'0');
    }
    for (unsigned i=4;i<length;i++) CHECK(name[i]=='x');
    CHECK(index<120 && !observation->listed[index]);
    observation->listed[index]=true;
    return 1;
}
static void directory_batches(struct ext4_blockdev *dev)
{
    ext4_dir directory={0};
    CHECK(ext4_dir_open(&directory,"/listed")==EOK);
    struct ext4_inode_ref ref;
    struct ext4_inode_block_range range;
    CHECK(ext4_fs_get_inode_ref_read(dev->fs,directory.f.inode,&ref)==EOK);
    CHECK(ext4_fs_get_inode_dblk_range(&ref,0,4,false,&range)==EOK);
    CHECK(ext4_fs_put_inode_ref(&ref)==EOK);
    CHECK(range.block && range.count==4 && !range.unwritten);
    prepare_data_read(dev,&directory.f);
    struct directory_observation observation={0};
    uint64_t position=0;
    CHECK(ext4_dir_iterate(&directory.f,&position,observe_directory,&observation,NULL)==EOK);
    CHECK(observation.entries==122 && position==UINT64_MAX);
    printf("directory read blocksize=%u width=%u batches=%u\n",dev->lg_bsize,width,batches);
    CHECK(width==4 && batches>0);

    clear(dev);
    position=0;
    observation=(struct directory_observation){0};
    fail_sector=(range.block+1)*(dev->lg_bsize/512);
    fail_pair_as_one_request=true;
    CHECK(ext4_dir_iterate(&directory.f,&position,observe_directory,&observation,NULL)==EIO);
    CHECK(observation.entries>2 && observation.entries<122 && position==dev->lg_bsize);
    fail_sector=UINT64_MAX;
    fail_pair_as_one_request=false;
    CHECK(ext4_dir_iterate(&directory.f,&position,observe_directory,&observation,NULL)==EOK);
    CHECK(observation.entries==122 && position==UINT64_MAX);
    CHECK(ext4_dir_close(&directory)==EOK);
    puts("directory read batches preserve the exact prefix and restart cookie on a failed successor");
}
struct prefix_observation { unsigned char (*bytes)[4096]; uint32_t seen; uint64_t offset; };
static void observe_prefix(void *context, unsigned index, const struct file_read_span *span)
{
    struct prefix_observation *observation = context;
    CHECK(index < 31 && !(observation->seen & (UINT32_C(1) << index)));
    CHECK(!span->error && span->completed == 4096);
    if (!observation->seen) CHECK(observation->bytes[31][0] == 0xcd);
    observation->seen |= UINT32_C(1) << index;
    for (unsigned j = 0; j < 4096; j++) CHECK(((unsigned char *)span->buffer)[j] == expected(observation->offset+j));
}
static void snapshot_read_run(struct ext4_blockdev *dev, uint32_t inode,
    const struct file_read_completion *completion)
{
    ext4_file opened;
    struct ext4_open_inode_snapshot snapshot = {0};
    CHECK(!ext4_fopen_inode_snapshot(&opened, "/", inode, &snapshot) && snapshot.readonly_epoch);
    struct ext4_inode_ref ref;
    struct ext4_inode_block_range extent;
    CHECK(!ext4_fs_get_inode_ref_read(dev->fs, inode, &ref));
    CHECK(!ext4_fs_get_inode_dblk_range(&ref, 0, 2, false, &extent));
    CHECK(!ext4_fs_put_inode_ref(&ref) && extent.block && extent.count == 2 && !extent.unwritten);

    unsigned size = dev->lg_bsize;
    unsigned char *output = malloc(2U * size);
    CHECK(output);
    struct file_read_span spans[2] = {{0, output, size, 0, 0}, {size, output + size, size, 0, 0}};
    file_completion = completion;
    file_completed = 0;
    CHECK(!ext4_fpread_snapshot_batch(&opened, spans, 2, &read_workspace, 2U*size-19,
        completion, EXT4_PREAD_PAD_EOF, &snapshot));
    CHECK(file_completed == 3 && spans[0].completed == size && spans[1].completed == size-19);
    for (unsigned i = 0; i < 2U*size-19; i++) CHECK(output[i] == expected(i));

    file_completed = 0;
    short_sector = (extent.block+1U) * (size/512);
    CHECK(ext4_fpread_snapshot_batch(&opened, spans, 2, &read_workspace, 2U*size-19,
        completion, EXT4_PREAD_PAD_EOF, &snapshot) == EIO);
    CHECK(file_completed == 3 && !spans[0].error && spans[0].completed == size &&
        spans[1].error == EIO && !spans[1].completed);
    short_sector = UINT64_MAX;
    file_completion = NULL;

    uint64_t first = 8U*4096U - size;
    spans[0].offset = first;
    spans[1].offset = first + size;
    CHECK(!ext4_fpread_snapshot_batch(&opened, spans, 2, &read_workspace, UINT64_MAX,
        NULL, EXT4_PREAD_PAD_EOF, &snapshot));
    CHECK(spans[0].completed == size && spans[1].completed == size);
    for (unsigned i = 0; i < 2U*size; i++) CHECK(output[i] == expected(first+i));
    CHECK(!ext4_fclose(&opened));
    free(output);
}
int main(int argc,char **argv)
{
    CHECK(argc==2 && fault_block_open(&disk,argv[1])==0);
    unsigned char physical[512];
    struct ext4_blockdev_iface iface={.open=dev_open,.close=dev_open,.bread=dev_read,.bread_batch=dev_batch,.bwrite=dev_write,
        .ph_bsize=512,.ph_bcnt=disk.device.capacity_bytes/512,.ph_bbuf=physical};
    struct ext4_blockdev dev={.bdif=&iface,.part_size=disk.device.capacity_bytes};
    CHECK(ext4_device_register(&dev,"batch")==EOK && ext4_mount("batch","/",true)==EOK);
    ext4_file file;CHECK(ext4_fopen(&file,"/data","r")==EOK);
    unsigned char out[8][4096];struct file_read_span spans[8];
    for(unsigned i=0;i<8;i++)spans[i]=(struct file_read_span){i*4096,out[i],4096,0,0};
    const struct file_read_completion completion={observe_file_read,NULL};
    snapshot_read_run(&dev, file.inode, &completion);
    file_completion=&completion;file_completed=0;
    prepare_data_read(&dev,&file);CHECK(read_batch(&file,spans,8)==EOK && file_completed==255);
    suppress_progress=1;file_completed=0;
    CHECK(read_batch(&file,spans,8)==EOK && !file_completed);
    suppress_progress=0;
    file_completion=NULL;
    printf("file batch blocksize=%u width=%u batches=%u\n",dev.lg_bsize,width,batches);
    CHECK(width==8);
    for(unsigned i=0;i<8;i++){CHECK(!spans[i].error && spans[i].completed==4096);for(unsigned j=0;j<4096;j++)CHECK(out[i][j]==expected(i*4096+j));}
    const unsigned destinations[][8]={{0,1,2,3,4,5,6,7},{7,6,5,4,3,2,1,0},{0,7,3,5,1,6,2,4}};
    for(unsigned order=0;order<3;order++){
        for(unsigned i=0;i<8;i++)spans[i]=(struct file_read_span){i*4096,out[destinations[order][i]],4096,0,0};
        CHECK(read_batch(&file,spans,8)==EOK);
        for(unsigned i=0;i<8;i++){
            CHECK(!spans[i].error && spans[i].completed==4096);
            for(unsigned j=0;j<4096;j++)CHECK(((unsigned char *)spans[i].buffer)[j]==expected(i*4096+j));
        }
        void *saved=spans[7].buffer;
        for(unsigned i=0;i<7;i++){
            spans[7].buffer=(char *)spans[i].buffer+4095;
            unsigned before=batches;
            CHECK(read_batch(&file,spans,8)==EINVAL && batches==before && spans[7].error==EINVAL);
        }
        spans[7].buffer=saved;
    }
    for(unsigned i=0;i<8;i++)spans[i]=(struct file_read_span){i*4096,out[i],4096,0,0};
    /* 部分块使规划跨过工作区容量：前窗完整输出先交付，最后一窗直接返回。 */
    unsigned char (*many_bytes)[4096]=malloc(32*4096);CHECK(many_bytes);
    memset(many_bytes,0xcd,32*4096);
    struct file_read_span many[32];
    struct prefix_observation observation={many_bytes,0,dev.lg_bsize-17};
    const struct file_read_completion prefix_completion={observe_prefix,&observation};
    for(unsigned i=0;i<32;i++)many[i]=(struct file_read_span){observation.offset,many_bytes[i],4096,0,0};
    file_completion=&prefix_completion;suppress_progress=1;
    CHECK(read_batch(&file,many,32)==EOK && observation.seen);
    file_completion=NULL;suppress_progress=0;
    for(unsigned i=0;i<32;i++){
        CHECK(!many[i].error && many[i].completed==4096);
        for(unsigned j=0;j<4096;j++)CHECK(many_bytes[i][j]==expected(observation.offset+j));
    }
    free(many_bytes);
    /* Metadata is already resident; request-control work must be reusable. */
    allocation_attempts=0;track_allocations=2;
    for(unsigned i=0;i<3;i++)CHECK(read_batch(&file,spans,8)==EOK);
    for(unsigned i=0;i<3;i++)CHECK(read_batch(&file,spans,1)==EOK);
    track_allocations=0;
    printf("steady multi-page read allocation attempts=%u\n",allocation_attempts);
    CHECK(allocation_attempts==0);
    /* The cache owns the entire output page, including the EOF tail. A
     * sector-aligned read can use that capacity without a scratch page. */
    memset(out,0xcd,sizeof(out));
    spans[0]=(struct file_read_span){0,out[0],4096,0,0};
    allocation_attempts=0;track_allocations=2;
    CHECK(ext4_fpread_batch(&file,spans,1,NULL,123,NULL,EXT4_PREAD_PAD_EOF)==EOK);
    track_allocations=0;
    CHECK(!allocation_attempts && spans[0].completed==123 && !spans[0].error);
    for(unsigned i=0;i<123;i++)CHECK(out[0][i]==1);
    for(unsigned i=512;i<4096;i++)CHECK(out[0][i]==0xcd);
    spans[0]=(struct file_read_span){0,out[0],4096,0,0};memset(out[0],0xcd,4096);
    CHECK(ext4_fpread_batch(&file,spans,1,NULL,123,NULL,false)==EOK && spans[0].completed==123);
    for(unsigned i=123;i<4096;i++)CHECK(out[0][i]==0xcd);
    unsigned depth=0;
    const struct ext4_lock read_scope={.lock=enter_read_scope,.read_lock=enter_read_scope,
        .unlock=leave_read_scope,.context=&depth};
    CHECK(ext4_mount_setup_locks("/",&read_scope)==EOK);
    CHECK(ext4_fpread_batch(&file,spans,1,NULL,123,NULL,0)==EOK && !depth);
    enter_read_scope(&depth);
    CHECK(ext4_fpread_batch(&file,spans,1,NULL,123,NULL,EXT4_PREAD_LOCK_HELD)==EOK);
    CHECK(depth==1 && spans[0].completed==123);
    leave_read_scope(&depth);
    spans[0]=(struct file_read_span){0,out[0],4096,0,0};
    observed_mount_depth=&depth;
    expected_mount_depth=1;
    CHECK(ext4_fpread_batch(&file,spans,1,NULL,UINT64_MAX,NULL,0)==EOK);
    expected_mount_depth=0;
    CHECK(ext4_fpread_batch(&file,spans,1,NULL,UINT64_MAX,NULL,EXT4_PREAD_DETACH_LAST)==EOK);
    CHECK(observed_submissions==2 && spans[0].completed==4096 && !depth);
    observed_mount_depth=NULL;
    CHECK(ext4_mount_setup_locks("/",NULL)==EOK && !depth);
    puts("batch read scopes preserve a borrowed lock and release an owned lock before detached I/O");
    puts("cache EOF tail uses final output storage; ordinary read preserves its untouched suffix");
    CHECK(ext4_fpread_batch(&file,spans,8,NULL,UINT64_MAX, NULL, false)==ENOMEM);
    for(unsigned i=0;i<8;i++)CHECK(spans[i].error==ENOMEM && !spans[i].completed);
    struct file_read_workspace aliased_workspace;
    struct file_read_span endpoint[3]={{65536+123,(void *)(UINTPTR_MAX-7),8,0,0},
        {65536+123,out[0],8,0,0},{65536+123,(void *)UINTPTR_MAX,1,0,0}};
    CHECK(read_batch(&file,endpoint,2)==EOK && !endpoint[0].completed && !endpoint[1].completed);
    CHECK(read_batch(&file,endpoint,3)==EINVAL && endpoint[2].error==EINVAL);
    struct file_read_span overlap={0,&aliased_workspace,sizeof(aliased_workspace),0,0};
    CHECK(ext4_fpread_batch(&file,&overlap,1,&aliased_workspace,UINT64_MAX, NULL, false)==EINVAL);
    union {struct file_read_workspace workspace;struct file_read_span spans[2];} aliased;
    aliased.spans[0]=(struct file_read_span){0,out[0],4096,0,0};
    CHECK(ext4_fpread_batch(&file,aliased.spans,1,&aliased.workspace,UINT64_MAX, NULL, false)==EINVAL);
    memset(out,0xcd,sizeof(out));
    spans[0]=(struct file_read_span){4090,out[0],4096,0,0};
    spans[1]=(struct file_read_span){8192,out[1],4096,0,0};
    CHECK(ext4_fpread_batch(&file,spans,2,&read_workspace,4096, NULL, false)==EOK);
    CHECK(spans[0].size==4096 && spans[0].completed==6 && spans[1].size==4096 && !spans[1].completed);
    for(unsigned i=0;i<4096;i++)CHECK(out[0][i]==(i<6?1:0xcd) && out[1][i]==0xcd);
    for(unsigned i=0;i<8;i++)spans[i]=(struct file_read_span){i*4096,out[i],4096,0,0};
    CHECK(read_batch(&file,spans,8)==EOK);
    struct held_read held={.file=&file};
    memset(held.bytes,0xcd,sizeof(held.bytes));
    for(unsigned i=0;i<2;i++)held.spans[i]=(struct file_read_span){i*4096,held.bytes[i],4096,0,0};
    pthread_t reader;CHECK(pthread_create(&reader,NULL,read_while_held,&held)==0);
    CHECK(pthread_mutex_lock(&hold_lock)==0);
    while(!read_held)CHECK(pthread_cond_wait(&hold_changed,&hold_lock)==0);
    CHECK(held_count==2 && held_spans==held.workspace.reads);
    struct block_read_span submitted[2];memcpy(submitted,held_spans,sizeof(submitted));
    CHECK(pthread_mutex_unlock(&hold_lock)==0);
    /* The first request owns its mapped descriptors while device I/O waits;
     * a second complete read must neither borrow nor overwrite that storage. */
    CHECK(read_batch(&file,spans,8)==EOK && !memcmp(submitted,held_spans,sizeof(submitted)));
    for(unsigned i=0;i<sizeof(held.bytes);i++)CHECK(((unsigned char *)held.bytes)[i]==0xcd);
    CHECK(pthread_mutex_lock(&hold_lock)==0);release_read=1;
    CHECK(pthread_cond_broadcast(&hold_changed)==0 && pthread_mutex_unlock(&hold_lock)==0);
    CHECK(pthread_join(reader,NULL)==0 && held.result==EOK);
    for(unsigned i=0;i<2;i++){
        CHECK(!held.spans[i].error && held.spans[i].completed==4096);
        for(unsigned j=0;j<4096;j++)CHECK(held.bytes[i][j]==expected(i*4096+j));
    }
    puts("held request descriptors and independent concurrent workspace passed");
    spans[0]=(struct file_read_span){1,out[0],17,0,0};
    spans[1]=(struct file_read_span){4096,out[1],4096,0,0};
    allocation_attempts=0;track_allocations=2;
    CHECK(read_batch(&file,spans,2)==ENOMEM);track_allocations=0;
    CHECK(allocation_attempts==1 && spans[0].error==ENOMEM && !spans[0].completed);
    CHECK(!spans[1].error && spans[1].completed==4096 && out[1][0]==2);
    /* Mixed holes, EOF and unaligned fragments preserve independent results. */
    const uint64_t offsets[8]={32761,32768,40000,49150,65530,65536+123,4093,131072};
    clear(&dev);memset(out,0xcd,sizeof(out));
    for(unsigned i=0;i<8;i++)spans[i]=(struct file_read_span){offsets[i],out[i],4096,0,0};
    CHECK(read_batch(&file,spans,8)==EOK);
    for(unsigned i=0;i<8;i++){
        size_t n=offsets[i]>=65536+123?0:65536+123-offsets[i];if(n>4096)n=4096;
        CHECK(!spans[i].error && spans[i].completed==n);
        for(unsigned j=0;j<n;j++)CHECK(out[i][j]==expected(offsets[i]+j));
        for(unsigned j=n;j<4096;j++)CHECK(out[i][j]==0xcd);
    }
    /* One output buffer still batches the disk fragments on both sides of a
     * sparse range; output count does not limit device request width. */
    prepare_data_read(&dev,&file);memset(out,0xcd,sizeof(out));
    spans[0]=(struct file_read_span){7*4096,out,6*4096,0,0};
    CHECK(read_batch(&file,spans,1)==EOK);
    CHECK(!spans[0].error && spans[0].completed==6*4096);
    printf("scalar sparse read blocksize=%u width=%u batches=%u\n",dev.lg_bsize,width,batches);
    CHECK(width==2 && batches==1);
    for(unsigned i=0;i<6*4096;i++)CHECK(((unsigned char *)out)[i]==expected(7*4096+i));
    /* One physical failure leaves other spans valid, including a successful prefix. */
    clear(&dev);struct ext4_inode_ref ref;ext4_fsblk_t home,tail;
    CHECK(ext4_fs_get_inode_ref(dev.fs,file.inode,&ref)==EOK);
    CHECK(ext4_fs_get_inode_dblk_idx(&ref,1,&home,true)==EOK && home);
    CHECK(ext4_fs_get_inode_dblk_idx(&ref,12*4096/dev.lg_bsize,&tail,true)==EOK && tail);
    CHECK(ext4_fs_put_inode_ref(&ref)==EOK);
    short_sector=home*(dev.lg_bsize/512);
    spans[0]=(struct file_read_span){dev.lg_bsize,out[0],4096,0,0};
    spans[1]=(struct file_read_span){16384,out[1],4096,0,0};
    CHECK(read_batch(&file,spans,2)==EIO && spans[0].error==EIO && !spans[0].completed);
    CHECK(!spans[1].error && spans[1].completed==4096);
    short_sector=UINT64_MAX;
    width=batches=0;
    fail_sector=tail*(dev.lg_bsize/512);
    spans[0]=(struct file_read_span){7*4096,out,6*4096,0,0};
    CHECK(read_batch(&file,spans,1)==EIO && spans[0].error==EIO && spans[0].completed==5*4096);
    CHECK(width==2 && batches==1);
    for(unsigned i=0;i<5*4096;i++)CHECK(((unsigned char *)out)[i]==expected(7*4096+i));
    fail_sector=UINT64_MAX;CHECK(read_batch(&file,spans,1)==EOK && spans[0].completed==6*4096);
    spans[0]=(struct file_read_span){dev.lg_bsize-17,out[0],4096,0,0};
    spans[1]=(struct file_read_span){16384,out[1],4096,0,0};
    for(unsigned suppressed=0;suppressed<2;suppressed++){
        clear(&dev);fail_sector=home*(dev.lg_bsize/512);
        file_completion=&completion;file_completed=0;suppress_progress=suppressed;
        CHECK(read_batch(&file,spans,2)==EIO);
        CHECK(spans[0].error==EIO && spans[0].completed==17);
        CHECK(!spans[1].error && spans[1].completed==4096 && out[1][0]==5);
        /* With a block at least as large as the span, both fragments are
         * partial synchronous reads: its error is publishable before DMA. */
        unsigned immediate=spans[0].size<=dev.lg_bsize ? 1 : 0;
        CHECK(file_completed==(suppressed?immediate:3));
        file_completion=NULL;suppress_progress=0;
    }
    fail_sector=UINT64_MAX;CHECK(read_batch(&file,spans,2)==EOK && spans[0].completed==4096);
    clear(&dev);spans[0]=(struct file_read_span){0,out[0],4096,0,0};
    spans[1]=(struct file_read_span){0,out[0]+1,17,0,0};
    CHECK(read_batch(&file,spans,2)==EINVAL && batches==0);
    spans[1]=(struct file_read_span){UINT64_MAX,out[1],17,0,0};
    CHECK(read_batch(&file,spans,2)==EINVAL && batches==0);
    CHECK(read_batch(&file,NULL,0)==EOK && batches==0);
    /* Cache's newer content wins over the disk even before checkpoint. */
    struct ext4_block cached={0};CHECK(ext4_block_get(&dev,&cached,home)==EOK);
    memset(cached.data,0xa5,dev.lg_bsize);cached.buf->journal_pending=1;
    spans[0] = (struct file_read_span){0, out, 3 * dev.lg_bsize, 0, 0};
    CHECK(read_batch(&file, spans, 1) == EOK && spans[0].completed == spans[0].size);
    for (unsigned i = 0; i < spans[0].size; i++) {
        unsigned char want = i >= dev.lg_bsize && i < 2 * dev.lg_bsize ? 0xa5 : expected(i);
        CHECK(((unsigned char *)out)[i] == want);
    }
    cached.buf->journal_pending=0;CHECK(ext4_block_set(&dev,&cached)==EOK);
    struct ext4_inode_ref mapping;
    CHECK(ext4_fs_get_inode_ref_read(dev.fs,file.inode,&mapping)==EOK);
    bool extents=ext4_inode_has_flag(mapping.inode,EXT4_INODE_FLAG_EXTENTS);
    CHECK(ext4_fs_put_inode_ref(&mapping)==EOK);
    if (!extents) {
        struct ext4_read_extent_cache hint={0};
        struct block_read_span disk_read;
        struct file_read_span page={12*4096,out,dev.lg_bsize,0,0};
        clear(&dev);
        CHECK(ext4_file_plan_disk_read(&file,&page,&hint,1,&disk_read));
        CHECK(disk_read.offset==dev.part_offset+tail*dev.lg_bsize &&
            disk_read.buffer==out && disk_read.size==dev.lg_bsize);
    } else {
        struct ext4_read_extent_cache hint={0};
        spans[0]=(struct file_read_span){dev.lg_bsize,out[0],sizeof(out[0]),0,0};
        CHECK(ext4_fpread_cached_batch(&file,spans,1,&read_workspace,UINT64_MAX,NULL,
            0,&hint,1)==EOK);
        CHECK(hint.epoch==1 && hint.count==1 && hint.accepted_eof==65536+123 &&
            hint.runs[0].first==0 && out[0][0]==expected(dev.lg_bsize));
        spans[0].offset=0;
        CHECK(ext4_fpread_cached_batch(&file,spans,1,&read_workspace,UINT64_MAX,NULL,
            EXT4_PREAD_DETACH_LAST,&hint,1)==EOK && out[0][0]==1);
        /* A new lease epoch must discard even a previously accepted mapping. */
        hint.runs[0].block=dev.lg_bcnt;
        hint.accepted_eof=UINT64_MAX;
        CHECK(ext4_fpread_cached_batch(&file,spans,1,&read_workspace,UINT64_MAX,NULL,
            EXT4_PREAD_DETACH_LAST,&hint,2)==EOK);
        CHECK(hint.epoch==2 && hint.runs[0].block<dev.lg_bcnt &&
            hint.accepted_eof==65536+123 && spans[0].completed==4096 && out[0][0]==1);
        struct block_read_span disk_read;
        struct file_read_span page={0,out,dev.lg_bsize,0,0};
        clear(&dev);
        CHECK(ext4_file_plan_disk_read(&file,&page,&hint,2,&disk_read));
        CHECK(disk_read.offset==dev.part_offset+hint.runs[0].block*dev.lg_bsize &&
            disk_read.buffer==out && disk_read.size==dev.lg_bsize);
        CHECK(ext4_block_get(&dev,&cached,hint.runs[0].block)==EOK);
        cached.buf->journal_pending=1;
        CHECK(!ext4_file_plan_disk_read(&file,&page,&hint,2,&disk_read));
        cached.buf->journal_pending=0;
        CHECK(ext4_block_set(&dev,&cached)==EOK);
        page.offset=8*4096;
        CHECK(!ext4_file_plan_disk_read(&file,&page,&hint,2,&disk_read));
        page.offset=65536;
        CHECK(!ext4_file_plan_disk_read(&file,&page,&hint,2,&disk_read));
    }
    directory_batches(&dev);
    CHECK(ext4_fclose(&file)==EOK && ext4_umount("/")==EOK && ext4_device_unregister("batch")==EOK);
    fault_block_close(&disk);
    puts("file batch holes/EOF/fragments/current cache/OOM/short/error/retry passed");return 0;
}
