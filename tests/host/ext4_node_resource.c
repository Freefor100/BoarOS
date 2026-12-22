#define main original_file_io_main
#include "file_io_concurrency.c"
#undef main
#include "../../fs/ext4_backend.h"
#include <ext4_fs.h>
#include <ext4_journal.h>
#include <stdlib.h>
static unsigned qualified;
static struct kernel_rwlock *first_qualification;
static uint32_t checked_inode;
static void *watched_owner;
static unsigned watched_frees;
void __real_kernel_heap_release(struct kernel_heap *,void *);
void __wrap_kernel_heap_release(struct kernel_heap *heap,void *owner)
{ if(owner && owner==watched_owner) {watched_frees++;watched_owner=NULL;} __real_kernel_heap_release(heap,owner); }
static void check_inode_writer(void)
{
    struct kernel_lock_guard *g=kernel_io_context_current()->locks;
    while(g && (g->lock->rank!=31 || g->lock->key!=checked_inode))g=g->previous;
    assert(g && g->write && g->owner==kernel_io_context_current());
    if (!qualified) first_qualification=g->lock;
    assert(g->lock==first_qualification);
    qualified++;
}
/* An in-place journal edit finalizes its private record in ext4.c.
 * The full block path submits a dirty range from ext4_trans.c. */
void __real_ext4_fs_set_inode_checksum(struct ext4_inode_ref *);
void __wrap_ext4_fs_set_inode_checksum(struct ext4_inode_ref *ref)
{
    if (checked_inode && ref->index==checked_inode) check_inode_writer();
    __real_ext4_fs_set_inode_checksum(ref);
}
int __real_jbd_trans_set_block_dirty_range(struct jbd_trans *,struct ext4_block *,uint32_t,uint32_t);
int __wrap_jbd_trans_set_block_dirty_range(struct jbd_trans *trans,struct ext4_block *block,uint32_t offset,uint32_t length)
{
    int result=__real_jbd_trans_set_block_dirty_range(trans,block,offset,length);
    if(!result && checked_inode && length==ext4_get16(&trans->operation.fs->sb,inode_size))
        check_inode_writer();
    return result;
}
static int fail_bind;
static unsigned replay_create,replayed,binds;
static struct boaros_lwext4_resource **last_bound_slot;
int __real_boaros_lwext4_inode_get(struct boaros_lwext4_domain *,uint32_t,struct boaros_lwext4_resource **);
int __wrap_boaros_lwext4_inode_get(struct boaros_lwext4_domain *domain,uint32_t inode,struct boaros_lwext4_resource **owner)
{
    if(fail_bind) {int error=fail_bind;fail_bind=0;return error;}
    int result=__real_boaros_lwext4_inode_get(domain,inode,owner);
    if(!result) {binds++;last_bound_slot=owner;}return result;
}
struct replay_call { int (*apply)(void *);void *context; };
static int abort_prepared_create(void *opaque)
{
    struct replay_call *call=opaque;int result=call->apply(call->context);
    return result?result:ECANCELED;
}
int __real_ext4_metadata_execute(const char *,int (*)(void *),void *);
int __wrap_ext4_metadata_execute(const char *mount,int (*apply)(void *),void *context)
{
    if(replay_create) {
        replay_create=0;struct replay_call call={apply,context};unsigned before=binds;
        assert(__real_ext4_metadata_execute(mount,abort_prepared_create,&call)==ECANCELED);
        assert(binds==before+1 && last_bound_slot && *last_bound_slot);
        /* Replay the same real constructor after complete rollback. Its old
         * handle and inode reference must be returned before constructing again. */
        int result=__real_ext4_metadata_execute(mount,apply,context);
        assert(!result && binds==before+2);replayed++;return result;
    }
    return __real_ext4_metadata_execute(mount,apply,context);
}
static ext4_file *close_fault;
int __real_ext4_fclose(ext4_file *);
int __wrap_ext4_fclose(ext4_file *file)
{ if(file==close_fault)return EIO;return __real_ext4_fclose(file); }
extern unsigned mm_test_boot_cpus;
int main(int argc,char **argv)
{
    if(getenv("NODE_BOOT_CPUS"))mm_test_boot_cpus=strtoul(getenv("NODE_BOOT_CPUS"),NULL,10);
    assert(argc==2);setvbuf(stdout,NULL,_IONBF,0);mm_test_attach(0);mm_test_activate_task();
    struct physical_page_allocator pages={0},backend_pages={0};struct kernel_heap heap={0},backend_heap={0};
    initialize(&pages,&heap,arena,sizeof(arena));initialize(&backend_pages,&backend_heap,backend,sizeof(backend));
    uint64_t available=physical_page_available(&pages),backend_available=physical_page_available(&backend_pages);
    image=open(argv[1],O_RDWR);assert(image>=0);struct stat info;assert(!fstat(image,&info));
    struct kernel_page_cache cache={0};assert(!kernel_page_cache_init(&cache,&heap,&pages));
    struct kernel_block_device disk={.read=read_image,.write=write_image,.flush=flush_image,.capacity_bytes=info.st_size,.logical_block_size=512,.cache_mode=KERNEL_BLOCK_CACHE_WRITEBACK};
    int read_only=getenv("NODE_READ_ONLY")!=NULL;
    struct kernel_vfs_mount mount={0};assert(!kernel_block_register(&disk,KERNEL_BLOCK_DEVICE_NUMBER(106)) && !kernel_vfs_mount_ext4(&mount,&disk,&backend_heap,&cache,read_only));
    struct lwext4_mount_adapter *adapter=mount.private_data;struct kernel_vfs_path *root=NULL;
    assert(!adapter->backend_lock.parallel);
    printf("mount actual boot CPUs=%u resource callbacks=%u\n",mm_test_boot_cpus,adapter->locks.resource_acquire!=NULL);
    assert((adapter->locks.resource_acquire!=NULL)==(mm_test_boot_cpus>1));
    assert(!kernel_vfs_path_root(&mount,&heap,&root));
    printf("root inode alive before parallel: shared resource retained=%u\n",adapter->backend_lock.resources.rbh_root!=NULL);
    if(read_only || !adapter->device.fs->jbd_journal) {
        unsigned before=binds;struct kernel_vfs_stat stat;
        for(unsigned i=0;i<8;i++)assert(!kernel_vfs_stat_at(root,root,"/",1,&stat));
        assert(!((struct lwext4_node *)root->file.private_data)->inode_resource && binds==before && !adapter->backend_lock.resources.rbh_root);
        printf("PASS read-only/nojournal root and eight stats: inode resource bindings=%u\n",before);
        goto Cleanup;
    }
    assert(!!((struct lwext4_node *)root->file.private_data)->inode_resource==(mm_test_boot_cpus>1));
    assert(!kernel_vfs_start_journal_worker(&mount));
    assert(!!adapter->backend_lock.parallel==(mm_test_boot_cpus>1) &&
           !!adapter->instance.namespace_parallel==(mm_test_boot_cpus>1));
    {
        const char target[]="long/symbolic/link/with/contents/that/do/not/fit/inside/the/inode/itself";
        struct kernel_vfs_path *old=NULL;
        char text[sizeof(target)];
        size_t n;
        assert(!kernel_vfs_symlink_at(root,root,target,"held-link"));
        assert(!kernel_vfs_path_lookup(root,"held-link",9,&old));
        assert(!kernel_vfs_path_readlink(old,text,4,&n) && n==4 && !memcmp(text,target,n));
        struct lwext4_node *link=old->file.private_data;
        assert(!link->external_link);
        assert(!kernel_vfs_path_readlink(old,text,sizeof(text),&n) && n==sizeof(target)-1 &&
               !memcmp(text,target,n) && link->external_link);
        assert(!kernel_vfs_unlink_at(root,root,"held-link",0));
        assert(!kernel_vfs_symlink_at(root,root,"new","held-link"));
        assert(!kernel_vfs_readlink_at(root,root,"held-link",text,sizeof(text),&n) &&
               n==3 && !memcmp(text,"new",3));
        assert(!kernel_vfs_path_readlink(old,text,12,&n) && n==12 && !memcmp(text,target,n));
        assert(!kernel_vfs_path_release(&old));
        assert(!kernel_vfs_unlink_at(root,root,"held-link",0));
    }
    if(mm_test_boot_cpus==1) {
        struct kernel_vfs_file serial={0};struct kernel_vfs_stat stat;
        assert(!kernel_vfs_create_at(root,root,"serial-owner",0600,&serial,0));
        for(unsigned i=0;i<8;i++)assert(!kernel_vfs_file_set_mode(&serial,0600|(i&1?040:020)) &&
                                     !kernel_vfs_fstat(&serial,&stat));
        assert(!kernel_vfs_close(&serial) && !binds && !qualified);
        puts("PASS actual one-CPU journal workers retain serial namespace/backend with zero resource owners");
        goto Cleanup;
    }
    struct kernel_vfs_file file={0};assert(!kernel_vfs_create_at(root,root,"node-owner",0600,&file,0));
    checked_inode=kernel_vfs_file_inode(&file);
    /* Observe the live binding and transaction lock directly. Lock
     * initialization can be inlined into the resource constructor. */
    struct lwext4_node *live=file.private_data;
    watched_owner=live->inode_resource;
    assert(watched_owner);
    unsigned before=binds;
    for(unsigned i=0;i<8;i++) {
        assert(!kernel_vfs_file_set_mode(&file,0600|(i&1?040:020)));
        assert(live->inode_resource==watched_owner && !watched_frees);
    }
    assert(qualified==8 && binds==before);
    puts("PASS eight inode transactions used the same live inode and write lock");
    checked_inode=0;
    struct kernel_vfs_stat stat;unsigned read_before=binds;
    for(unsigned i=0;i<8;i++) {
        struct kernel_vfs_file reader={0};const struct kernel_vfs_open_request request={.flags=KERNEL_VFS_OPEN_FOLLOW};
        assert(!kernel_vfs_open_at(root,root,"node-owner",&request,&reader,NULL));
        assert(!kernel_vfs_stat_at(root,root,"node-owner",1,&stat) && !kernel_vfs_close(&reader));
    }
    assert(binds==read_before);
    puts("PASS eight read-only consumers on a live identity reuse the existing inode binding");
    struct kernel_vfs_file candidate={0};
    assert(!adapter->instance.ops->open(&mount,NULL,kernel_vfs_file_inode(&file),file.mode,&candidate));
    assert(candidate.private_data==file.private_data && !kernel_vfs_close(&candidate));
    unsigned external=adapter->instance.external_files;adapter->instance.external_files=UINT32_MAX;
    assert(adapter->instance.ops->open(&mount,NULL,kernel_vfs_file_inode(&file),file.mode,&candidate)==-KERNEL_EOVERFLOW);
    adapter->instance.external_files=external;assert(!candidate.private_data && !watched_frees);
    fail_bind=ENOMEM;
    assert(kernel_vfs_create_at(root,root,"failed-pin",0600,&candidate,0)==-KERNEL_ENOMEM);
    assert(!candidate.private_data && kernel_vfs_stat_at(root,root,"failed-pin",1,&stat)==-KERNEL_ENOENT);
    replay_create=1;
    assert(!kernel_vfs_create_at(root,root,"replayed-pin",0600,&candidate,0) && replayed==1);
    assert(!kernel_vfs_close(&candidate) && !kernel_vfs_unlink_at(root,root,"replayed-pin",0));
    puts("PASS candidate loser/overflow, pre-accept pin ENOMEM rollback and same-constructor abort/replay return their references");
    /* A positive name now owns an internal file. Drop only that cache owner
     * while the actual user file still keeps this inode/resource alive. */
    (void)kernel_vfs_reclaim_clean(adapter->instance.heap->page_allocator,UINT64_MAX);
    struct kernel_vfs_node *closing=file.private_data;close_fault=lwext4_node_file(closing);
    assert(!kernel_vfs_close(&file) && adapter->instance.cleanup_nodes && !watched_frees && ((struct lwext4_node *)closing)->inode_resource);
    close_fault=NULL;
    puts("PASS failed close retains inode resource until mount cleanup retries the actual handle");
    assert(!ext4_journal_group_drain(adapter->mount_point));
Cleanup:
    /* Keep the attached root owned by the mount through prepare_detach. Its
     * private handle closes before detach releases that last path identity. */
    struct kernel_vfs_mount *parent=NULL;struct kernel_vfs_path *covered=NULL;
    assert(!kernel_tmpfs_create(&heap,0,"",&parent) &&
           !kernel_vfs_path_root(parent,&heap,&covered) &&
           !kernel_vfs_mount_attach(&mount,covered));
    assert(!kernel_vfs_path_release(&root));
    struct lwext4_node *mounted_root=mount.root_path->file.private_data;
    close_fault=lwext4_node_file(&mounted_root->node);
    assert(kernel_vfs_mount_prepare_detach(&mount,NULL)==-KERNEL_EIO &&
           !mounted_root->node.closed);
    if(!read_only && adapter->device.fs->jbd_journal && mm_test_boot_cpus>1)assert(mounted_root->inode_resource);
    close_fault=NULL;
    assert(!kernel_vfs_mount_prepare_detach(&mount,NULL));
    printf("prepared attached root: closed=%u resource retained=%u\n",
           mounted_root->node.closed,mounted_root->inode_resource!=NULL);
    assert(!kernel_vfs_mount_detach(&mount,NULL) && !kernel_vfs_unmount(&mount));
    /* A later mount consumes the same published boot configuration. */
    struct kernel_vfs_mount hot={0};struct kernel_vfs_path *hot_root=NULL;
    assert(!kernel_vfs_mount_ext4(&hot,&disk,&backend_heap,&cache,read_only));
    struct lwext4_mount_adapter *hot_adapter=hot.private_data;
    assert((hot_adapter->locks.resource_acquire!=NULL)==(mm_test_boot_cpus>1));
    assert(!kernel_vfs_path_root(&hot,&heap,&hot_root) && !kernel_vfs_mount_attach(&hot,covered));
    unsigned hot_parallel=!read_only && hot_adapter->device.fs->jbd_journal && mm_test_boot_cpus>1;
    assert(!!((struct lwext4_node *)hot_root->file.private_data)->inode_resource==hot_parallel);
    assert(!kernel_vfs_start_journal_worker(&hot));
    assert(!!hot_adapter->backend_lock.parallel==hot_parallel && !!hot_adapter->instance.namespace_parallel==hot_parallel);
    assert(!kernel_vfs_path_release(&hot_root) && !kernel_vfs_mount_prepare_detach(&hot,NULL) &&
           !kernel_vfs_mount_detach(&hot,NULL) && !kernel_vfs_unmount(&hot));
    printf("PASS later attached mount: actual boot CPUs=%u parallel=%u\n",mm_test_boot_cpus,hot_parallel);
    assert(!kernel_vfs_path_release(&covered) && !kernel_vfs_unmount(parent));
    if(qualified) assert(watched_frees==1 && !watched_owner);
    assert(!kernel_page_cache_destroy(&cache) && !kernel_block_unregister(&disk));
    puts("PASS attached root close fault/retry, prepare_detach/detach/unmount returns inode owner");
    assert(physical_page_available(&pages)==available && physical_page_available(&backend_pages)==backend_available);
    close(image);mm_test_finish();puts("PASS live inode resource owner returned");return 0;
}
