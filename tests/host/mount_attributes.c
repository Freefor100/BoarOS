#include <kernel/mm_backend.h>
#include <kernel/tmpfs.h>
#include <kernel/credentials.h>
#include <kernel/open_file.h>
#include <kernel/uaccess.h>
#include <kernel/heap.h>
#include <kernel/fs_context.h>
#include <kernel/namespace.h>
#include <kernel/uts.h>
#include <kernel/errno.h>
#include <kernel/task.h>
#include "../../kernel/syscall/private.h"
#include "../../fs/files/private.h"
#include "../../fs/open_file_internal.h"
#include "../../fs/vfs_objects.h"
#include <pthread.h>
#include <stdatomic.h>
#include <sched.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
extern _Thread_local uint64_t mm_test_context;
void mm_test_attach(unsigned);
void mm_test_bind(struct kernel_mm *);
void mm_test_bind_files(struct kernel_files *);
enum kernel_task_status kernel_task_mm_borrow_mutable(struct kernel_task *task,struct kernel_mm **mm)
{
    const struct kernel_mm *bound=0;
    enum kernel_task_status status=kernel_task_mm_borrow(task,&bound);
    if(!status)*mm=(struct kernel_mm *)bound;
    return status;
}
static unsigned char pool[16*1024*1024] __attribute__((aligned(16384)));
static struct physical_page_allocator pages;
static struct kernel_heap heap;
static struct arch_mmu_page_table kernel;
static uint64_t memlock_limit=UINT64_MAX;
uint64_t kernel_task_current_memlock_limit(void) { return memlock_limit; }
static void *access(uint64_t p) { return (void *)(uintptr_t)p; }
static int address_of(const void *p,uint64_t *out) { *out=(uintptr_t)p; return 1; }
void mm_test_fence(uint64_t address,int instructions) { (void)address;(void)instructions; }
static void opened(struct kernel_vfs_mount *mount,const char *name,unsigned mode,
                   struct kernel_open_file_description **file)
{int error;assert(!kernel_open_file_create_mode(&heap,mount,name,mode,file,&error)&&!error);}
static void execute(struct kernel_vfs_mount *mount)
{
    struct kernel_open_file_description *file=0;int error;
    assert(!kernel_open_file_create_executable(&heap,mount,"/file",&file,&error));
    assert(error==-KERNEL_EACCES && !file);
    struct kernel_vfs_path *root=0;assert(!kernel_vfs_path_root(mount,&heap,&root));
    assert(kernel_vfs_access_at(root,root,"/file",1,1)==-KERNEL_EACCES);
    assert(!kernel_vfs_access_at(root,root,"/",1,1));
    assert(!kernel_vfs_path_release(&root));
}
static void devices(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_path *root=0;struct kernel_vfs_file file={0};
    assert(!kernel_vfs_path_root(mount,&heap,&root));
    assert(!kernel_vfs_mknod_at(root,root,"/device",KERNEL_VFS_S_IFCHR|0666,0x103,0));
    assert(kernel_vfs_open(mount,"/device",&file)==-KERNEL_EACCES);
    const struct kernel_vfs_open_request path={.flags=KERNEL_VFS_OPEN_PATH_ONLY|KERNEL_VFS_OPEN_FOLLOW};
    assert(!kernel_vfs_open_at(root,root,"/device",&path,&file,0));
    struct kernel_vfs_stat st;assert(!kernel_vfs_path_stat(file.path,&st)&&st.rdev==0x103);
    assert(!kernel_vfs_access_at(root,root,"/device",6,1));
    assert(!kernel_vfs_path_release(&file.path));
    assert(!kernel_vfs_path_release(&root));
}
static void mapping(struct kernel_vfs_mount *mount,struct kernel_open_file_description **controller)
{
    const uint64_t p=BOAROS_PAGE_SIZE,a=0x40000,d=0x100000;
    struct arch_mmu_user_space space={0};
    struct kernel_mm mm={0},child={0};uint64_t out;
    assert(!arch_mmu_user_space_init(&space,&pages,&kernel)&&!kernel_mm_create(&mm,&space)&&!kernel_mm_vma_enable(&mm,&heap));
    assert(!kernel_mm_brk_initialize(&mm,0x10000,0x20000));
    assert(!kernel_mm_context(&mm,&mm_test_context));
    assert(!kernel_vfs_ftruncate(&(*controller)->file,3*p));
    for(unsigned shared=0;shared<2;shared++) {
        struct kernel_open_file_description *owner=*controller;assert(!kernel_open_file_acquire(owner));
        assert(!kernel_mm_mmap_file_private(&mm,&owner,a+shared*8*p,3*p,0,KERNEL_MM_READ,
            KERNEL_MM_MAP_FIXED|(shared?KERNEL_MM_MAP_SHARED:0),&out)&&!owner);
    }
    assert(!kernel_open_file_release(controller));
    assert(kernel_vfs_unmount(mount)==-KERNEL_EBUSY);
    assert(kernel_mm_mprotect(&mm,a,p,KERNEL_MM_READ|KERNEL_MM_EXECUTE)==KERNEL_MM_STATUS_ACCESS);
    assert(!kernel_mm_mprotect(&mm,a+p,p,0));
    assert(!kernel_mm_fork(&child,&mm));
    assert(kernel_mm_mprotect(&child,a+p,p,KERNEL_MM_EXECUTE)==KERNEL_MM_STATUS_ACCESS);
    assert(kernel_mm_mprotect(&child,a+8*p,p,KERNEL_MM_EXECUTE)==KERNEL_MM_STATUS_ACCESS);
    assert(!kernel_mm_mremap(&mm,a+p,p,p,3,d,&out)&&out==d);
    assert(kernel_mm_mprotect(&mm,d,p,KERNEL_MM_EXECUTE)==KERNEL_MM_STATUS_ACCESS);
    assert(!kernel_mm_mprotect(&mm,d,p,KERNEL_MM_READ));
    unsigned char byte=3;size_t done;
    assert(!kernel_copy_from_user(&mm,&byte,d,1,&done)&&done==1&&!byte);
    mm_test_context=0;assert(!kernel_mm_release(&child)&&!kernel_mm_release(&mm));
}
static void mmap_result_at(uint64_t address,int64_t fd,uint64_t protections,uint64_t flags,int expected)
{
    struct kernel_syscall_request request={.arguments={address,BOAROS_PAGE_SIZE,protections,flags,(uint64_t)fd,0}};
    struct kernel_syscall_result result;
    assert(!syscall_handle_mmap(kernel_task_current(),&request,&result));
    if(result.value!=expected)fprintf(stderr,"mmap admission fd=%lld prot=%llu flags=%llu got=%lld expected=%d\n",
        (long long)fd,(unsigned long long)protections,(unsigned long long)flags,(long long)result.value,expected);
    assert(result.action==KERNEL_SYSCALL_ACTION_RETURN&&result.value==expected);
}
static void mmap_result(int64_t fd,uint64_t protections,uint64_t flags,int expected)
{ mmap_result_at(0,fd,protections,flags,expected); }
static void admission(struct kernel_open_file_description **controller,int locking)
{
    struct arch_mmu_user_space space={0};struct kernel_mm mm={0};struct kernel_files files={0};
    assert(!arch_mmu_user_space_init(&space,&pages,&kernel)&&!kernel_mm_create(&mm,&space)&&!kernel_mm_vma_enable(&mm,&heap));
    assert(!kernel_mm_brk_initialize(&mm,0x10000,0x20000)&&!kernel_mm_context(&mm,&mm_test_context));
    assert(!kernel_files_create(&files,&heap));mm_test_bind(&mm);mm_test_bind_files(&files);
    if(!locking) {
        int64_t epoll;assert(!kernel_files_epoll_create1(&files,0,&epoll)&&epoll>=0);
        mmap_result(epoll,1,2,-KERNEL_ENODEV);
        mmap_result(epoll,2,1,-KERNEL_ENODEV);
    }
    /* 对同一真实普通文件，以打开模式区分EACCES与随后NOEXEC的EPERM。 */
    uint32_t fd;int error;assert(!kernel_files_find_free_fd(&files,&fd,&error)&&!error);
    struct kernel_vfs_mount *mount=(*controller)->file.mount;
    struct kernel_open_file_description *file=*controller;*controller=0;
    file->open_flags=1;assert(!kernel_files_install_new_owned_at(&files,fd,0,&file));
    if(!locking)mmap_result(fd,4,2,-KERNEL_EACCES);
    assert(!kernel_open_file_create(&heap,mount,"/file",&file,&error)&&!error);
    assert(!kernel_files_find_free_fd(&files,&fd,&error)&&!error);
    assert(!kernel_files_install_new_owned_at(&files,fd,0,&file));
    if(!locking) {
        mmap_result(fd,2|4,1,-KERNEL_EACCES);
        mmap_result(fd,4,2,-KERNEL_EPERM);
    } else {
        uint64_t address=0x40000,out;unsigned char byte=91;size_t done;
        assert(!kernel_mm_mmap_anonymous(&mm,address,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED,&out));
        assert(!kernel_copy_to_user(&mm,address,&byte,1,&done)&&done==1);
        struct kernel_heap_statistics before,after;kernel_heap_get_statistics(&heap,&before);
        struct kernel_mm_proc_memory original,current;assert(!kernel_mm_proc_memory_snapshot(&mm,&original));
        uint64_t available=physical_page_available(&pages);memlock_limit=1;
        mmap_result(fd,4,2|0x2000,-KERNEL_EAGAIN);
        mmap_result_at(address,fd,4,2|0x2000|0x10,-KERNEL_EAGAIN);
        mmap_result_at(address,fd,4,2|0x2000|0x100000,-KERNEL_EEXIST);
        mmap_result(fd,2|4,1|0x2000,-KERNEL_EAGAIN);
        mmap_result(-1,4,2|0x2000,-KERNEL_EBADF);
        memlock_limit=UINT64_MAX;byte=0;
        assert(!kernel_copy_from_user(&mm,&byte,address,1,&done)&&done==1&&byte==91);
        assert(!kernel_mm_proc_memory_snapshot(&mm,&current)&&original.virtual_bytes==current.virtual_bytes&&
            original.locked_bytes==current.locked_bytes&&original.resident_pages==current.resident_pages);
        kernel_heap_get_statistics(&heap,&after);
        assert(before.allocation_calls==after.allocation_calls&&before.live_allocations==after.live_allocations&&
            before.current_pages==after.current_pages&&physical_page_available(&pages)==available);
    }
    mm_test_bind_files(0);mm_test_bind(0);
    assert(!kernel_files_release(&files));
    mm_test_context=0;assert(!kernel_mm_release(&mm));
}
static int conversion_error(struct kernel_vfs_mount *mount,int read_only)
{ (void)mount;(void)read_only;return -KERNEL_EIO; }
static void reconfiguration(struct kernel_vfs_mount *mount,struct kernel_open_file_description *file)
{
    struct kernel_vfs_path *root=0;
    assert(!kernel_vfs_path_root(mount,&heap,&root));
    assert(!kernel_vfs_file_acquire_write(&file->file));
    assert(kernel_vfs_remount(root,1,NULL)==-KERNEL_EBUSY);
    assert(!kernel_vfs_mount_is_readonly(mount)&&mount->nodev&&mount->noexec);
    /* The same lifetime owner is retained by any dup/fork/mapping. */
    assert(!kernel_open_file_acquire(file));
    struct kernel_open_file_description *alias=file;
    assert(!kernel_open_file_release(&alias));
    assert(kernel_vfs_remount(root,1,NULL)==-KERNEL_EBUSY);
    /* Close the only writer before using read-only and metadata operations. */
    assert(!kernel_open_file_release(&file));
    assert(!kernel_vfs_remount(root,1|2,NULL));
    assert(kernel_vfs_mount_is_readonly(mount)&&mount->nosuid&&!mount->nodev&&!mount->noexec);
    struct kernel_vfs_file denied={0};
    assert(kernel_vfs_create(mount,"/denied",0600,&denied)==-KERNEL_EROFS);
    struct kernel_vfs_file read_only={0};struct kernel_vfs_stat before,after;
    assert(!kernel_vfs_open(mount,"/file",&read_only) && !kernel_vfs_fstat(&read_only,&before));
    kernel_vfs_file_accessed(&read_only,0);
    assert(!kernel_vfs_fstat(&read_only,&after));
    assert(before.atime.seconds==after.atime.seconds && before.atime.nanoseconds==after.atime.nanoseconds);
    assert(!kernel_vfs_close(&read_only));
    assert(!kernel_vfs_remount(root,0,NULL));
    struct kernel_vfs_instance *instance=mount->private_data;
    struct kernel_vfs_backend failed=*instance->ops;const struct kernel_vfs_backend *original=instance->ops;
    failed.remount=conversion_error;instance->ops=&failed;
    assert(kernel_vfs_remount(root,1|2|4|8,NULL)==-KERNEL_EIO);
    assert(!instance->read_only&&!mount->nosuid&&!mount->nodev&&!mount->noexec);
    instance->ops=original;
    assert(!kernel_vfs_create(mount,"/after-failure",0600,&denied));
    assert(!kernel_vfs_close(&denied));
    assert(!kernel_vfs_path_release(&root));
}
static struct kernel_vfs_file *racing_file;
static unsigned remount_entered;
extern unsigned mm_test_parked(unsigned);
static int pause_conversion(struct kernel_vfs_mount *mount,int read_only)
{
    (void)mount;assert(read_only);
    __atomic_store_n(&remount_entered,1,__ATOMIC_RELEASE);
    while (!mm_test_parked(1)) sched_yield();
    return 0;
}
static void *new_writer(void *unused)
{
    (void)unused;mm_test_attach(1);
    while (!__atomic_load_n(&remount_entered,__ATOMIC_ACQUIRE)) sched_yield();
    assert(kernel_vfs_file_acquire_write(racing_file)==-KERNEL_EROFS);
    assert(!racing_file->write_lease);
    return NULL;
}
static void reconfiguration_race(struct kernel_vfs_mount *mount,struct kernel_vfs_file *file)
{
    struct kernel_vfs_instance *instance=mount->private_data;
    struct kernel_vfs_backend paused=*instance->ops;const struct kernel_vfs_backend *original=instance->ops;
    paused.remount=pause_conversion;instance->ops=&paused;racing_file=file;
    struct kernel_vfs_path *root=0;assert(!kernel_vfs_path_root(mount,&heap,&root));
    pthread_t actor;assert(!pthread_create(&actor,NULL,new_writer,NULL));
    assert(!kernel_vfs_remount(root,1,NULL));
    assert(!pthread_join(actor,NULL));instance->ops=original;
    assert(!kernel_vfs_remount(root,0,NULL));
    assert(!kernel_vfs_path_release(&root));
}
static unsigned sync_entered,sync_calls;
static int pause_filesystem_sync(struct kernel_vfs_mount *mount)
{
    (void)mount;
    if (__atomic_fetch_add(&sync_calls,1,__ATOMIC_RELAXED)) return 0;
    __atomic_store_n(&sync_entered,1,__ATOMIC_RELEASE);
    while (!mm_test_parked(0)) sched_yield();
    return 0;
}
static void *mount_sync(void *argument)
{
    mm_test_attach(1);
    assert(!kernel_vfs_sync_mount(argument,NULL));
    return NULL;
}
static void reconfiguration_sync(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_instance *instance=mount->private_data;
    struct kernel_vfs_backend paused=*instance->ops;const struct kernel_vfs_backend *original=instance->ops;
    paused.sync_filesystem=pause_filesystem_sync;instance->ops=&paused;
    struct kernel_vfs_path *root=0;assert(!kernel_vfs_path_root(mount,&heap,&root));
    pthread_t actor;assert(!pthread_create(&actor,NULL,mount_sync,mount));
    while (!__atomic_load_n(&sync_entered,__ATOMIC_ACQUIRE)) sched_yield();
    assert(!kernel_vfs_remount(root,1,NULL));
    assert(!pthread_join(actor,NULL) && sync_calls==2);
    instance->ops=original;
    assert(!kernel_vfs_remount(root,0,NULL));
    assert(!kernel_vfs_path_release(&root));
}
static void mount_views(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_path *root=0,*source=0,*covered=0,*bound=0,*held=0,*resolved=0;
    assert(!kernel_vfs_path_root(mount,&heap,&root));
    assert(!kernel_vfs_mkdir_at(root,root,"/source",0755,0));
    assert(!kernel_vfs_mkdir_at(root,root,"/source/child",0755,0));
    assert(!kernel_vfs_mkdir_at(root,root,"/bind",0755,0));
    assert(!kernel_vfs_path_resolve(root,root,"/source",1,&source));
    assert(!kernel_vfs_path_resolve(root,root,"/bind",1,&covered));
    int result=kernel_vfs_bind_mount(source,covered,0);
    assert(!result);
    assert(!kernel_vfs_path_resolve(root,root,"/bind",1,&bound));
    assert(kernel_vfs_path_mount(bound)!=mount);
    assert(!kernel_vfs_path_resolve(root,root,"/bind/child",1,&held));
    assert(!kernel_vfs_rename_at(root,root,root,"/source/child","/source/renamed",0));
    char text[128];assert(!kernel_vfs_path_string(held,root,text,sizeof(text))&&!strcmp(text,"/bind/renamed"));
    assert(!kernel_vfs_path_resolve(root,root,"/bind/renamed",1,&resolved));
    assert(kernel_vfs_path_inode(resolved)==kernel_vfs_path_inode(held));
    assert(!kernel_vfs_path_release(&resolved));
    struct kernel_vfs_mount *nested=NULL;
    struct kernel_vfs_path *point=NULL;
    assert(!kernel_tmpfs_create(&heap,0,NULL,&nested));
    assert(!kernel_vfs_path_resolve(root,root,"/source/renamed",1,&point));
    assert(!kernel_vfs_mount_attach(nested,point)&&!kernel_vfs_path_release(&point));
    assert(kernel_vfs_rename_at(root,root,root,"/bind/renamed","/bind/moved",0)==-KERNEL_EBUSY);
    assert(kernel_vfs_unlink_at(root,root,"/bind/renamed",1)==-KERNEL_EBUSY);
    assert(!kernel_vfs_path_resolve(root,root,"/source/renamed",1,&point));
    assert(!kernel_vfs_umount(point,0)&&!kernel_vfs_path_release(&point));
    assert(!kernel_vfs_remount(bound,4096U|1U,NULL));
    assert(kernel_vfs_mkdir_at(bound,root,"readonly",0700,0)==-KERNEL_EROFS);
    assert(!kernel_vfs_mkdir_at(source,root,"writable",0700,0));
    assert(kernel_vfs_umount(bound,0)==-KERNEL_EBUSY);
    assert(!kernel_vfs_umount(bound,2));
    struct kernel_vfs_mount *unattached=NULL;
    assert(!kernel_tmpfs_create(&heap,0,NULL,&unattached));
    assert(kernel_vfs_mount_attach(unattached,held)==-KERNEL_EINVAL&&!kernel_vfs_unmount(unattached));
    assert(kernel_vfs_path_resolve(root,root,"/bind/renamed",1,&resolved)==-KERNEL_ENOENT);
    assert(!kernel_vfs_path_resolve(held,root,".",1,&resolved));
    assert(!kernel_vfs_path_release(&resolved)&&!kernel_vfs_path_release(&held));
    assert(!kernel_vfs_path_release(&bound)&&!kernel_vfs_path_release(&source)&&!kernel_vfs_path_release(&covered));
    assert(!kernel_vfs_path_release(&root));
}
void kernel_page_cache_put_batch(struct kernel_page_cache *cache,struct kernel_page_cache_read_page *pages,size_t count)
{ (void)cache;(void)pages;(void)count;__builtin_trap(); }
enum kernel_page_cache_status kernel_page_cache_run_cpu0_borrowing(
    struct kernel_page_cache *cache,void (*execute)(void *),void *argument,
    const struct kernel_lock_guard *borrowed)
{
    (void)cache;(void)execute;(void)argument;(void)borrowed;
    __builtin_trap();
}
int kernel_page_cache_writeback_mount(struct kernel_page_cache *cache,
    struct kernel_vfs_node **nodes,size_t count)
{
    (void)nodes;
    assert(!cache && !count);
    return 0;
}
static _Thread_local unsigned delayed_constructor;
static unsigned constructor_entered,constructor_release,constructor_done,publish_during_snapshot;
static unsigned publish_sync_calls[3];
static struct kernel_vfs_backend delayed_observer;
static int delayed_sync(struct kernel_vfs_mount *mount)
{ (void)mount;publish_sync_calls[2]++;return 0; }
extern void __real_kernel_vfs_mount_initialize(struct kernel_vfs_mount *);
void __wrap_kernel_vfs_mount_initialize(struct kernel_vfs_mount *mount)
{
    if (delayed_constructor) {
        delayed_constructor=0;
        struct kernel_vfs_instance *instance=mount->private_data;
        delayed_observer=*instance->ops;delayed_observer.sync_filesystem=delayed_sync;instance->ops=&delayed_observer;
        __atomic_store_n(&constructor_entered,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&constructor_release,__ATOMIC_ACQUIRE)) sched_yield();
    }
    __real_kernel_vfs_mount_initialize(mount);
}
static unsigned allocation_fail_at,allocation_calls,plain_allocation_fail;
extern enum kernel_heap_status __real_kernel_heap_allocate(struct kernel_heap *,size_t,void **);
enum kernel_heap_status __wrap_kernel_heap_allocate(struct kernel_heap *heap,size_t size,void **owner)
{
    if (plain_allocation_fail) {plain_allocation_fail=0;return KERNEL_HEAP_STATUS_EMPTY;}
    if (publish_during_snapshot) {
        publish_during_snapshot=0;__atomic_store_n(&constructor_release,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&constructor_done,__ATOMIC_ACQUIRE)) sched_yield();
    }
    return __real_kernel_heap_allocate(heap,size,owner);
}
extern enum kernel_heap_status __real_kernel_heap_allocate_zeroed(struct kernel_heap *,size_t,size_t,void **);
enum kernel_heap_status __wrap_kernel_heap_allocate_zeroed(struct kernel_heap *h,size_t n,size_t size,void **out)
{
    if (allocation_fail_at && ++allocation_calls==allocation_fail_at) return KERNEL_HEAP_STATUS_EMPTY;
    return __real_kernel_heap_allocate_zeroed(h,n,size,out);
}
static void created_tree_failures(struct kernel_vfs_mount *parent)
{
    for(unsigned fail=0;fail<10;fail++){
        struct kernel_heap_statistics before,after;kernel_heap_get_statistics(&heap,&before);
        struct kernel_vfs_mount *mount=NULL;struct kernel_vfs_path *root=NULL;
        assert(!kernel_tmpfs_create(&heap,0,NULL,&mount));
        allocation_calls=0;allocation_fail_at=fail;
        int error=kernel_vfs_detach_created_mount(mount,&heap,1,&root);
        allocation_fail_at=0;
        if(error){assert(error==-KERNEL_ENOMEM&&!root&&!mount->root_path);assert(!kernel_vfs_unmount(mount));}
        else {assert(root&&mount->root_path==root&&mount->detached_tree);kernel_vfs_close_tree(mount);assert(!kernel_vfs_path_release(&root));}
        assert(!kernel_vfs_reap_mounts());kernel_heap_get_statistics(&heap,&after);
        assert(before.live_allocations==after.live_allocations);
    }
    for(unsigned fail=0;fail<4;fail++){
        struct kernel_heap_statistics before,after;kernel_heap_get_statistics(&heap,&before);
        struct kernel_vfs_mount *mount=NULL;struct kernel_vfs_path *root=NULL;
        struct kernel_open_file_description *file=NULL;
        assert(!kernel_tmpfs_create(&heap,0,NULL,&mount)&&!kernel_vfs_detach_created_mount(mount,&heap,1,&root));
        allocation_calls=0;allocation_fail_at=fail;
        int error=kernel_mount_namespace_take_tree(&root,&heap,&file);
        allocation_fail_at=0;
        if(error){assert(error==-KERNEL_ENOMEM&&!file);if(root){kernel_vfs_close_tree(mount);assert(!kernel_vfs_path_release(&root));}}
        else {assert(!root&&file&&!kernel_open_file_release(&file));}
        assert(!kernel_vfs_reap_mounts());kernel_heap_get_statistics(&heap,&after);
        assert(before.live_allocations==after.live_allocations);
    }
    struct kernel_vfs_path *parent_root=NULL,*target=NULL,*created=NULL;
    struct kernel_vfs_mount *mount=NULL;
    assert(!kernel_vfs_path_root(parent,&heap,&parent_root));
    assert(!kernel_vfs_path_resolve(parent_root,parent_root,"/file",1,&target));
    assert(!kernel_tmpfs_create(&heap,0,NULL,&mount)&&!kernel_vfs_detach_created_mount(mount,&heap,1,&created));
    assert(kernel_vfs_move_mount(created,target,0)==-KERNEL_EINVAL&&mount->detached_tree&&!target->mounted_here);
    kernel_vfs_close_tree(mount);
    assert(!kernel_vfs_path_release(&created)&&!kernel_vfs_path_release(&target)&&!kernel_vfs_path_release(&parent_root));
    assert(!kernel_vfs_reap_mounts());
    puts("PASS created-tree: root/namespace allocation failures and invalid target preserve ownership");
}
static void mount_view_tree(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_path *root=0,*source=0,*nested=0,*covered=0,*path=0,*copy=0,*tree=0,*held=0;
    struct kernel_vfs_mount *first=0,*second=0;
    assert(!kernel_vfs_path_root(mount,&heap,&root));
    const char *directories[]={"/instance","/copy","/tree","/failed"};
    for (unsigned i=0;i<4;i++) assert(!kernel_vfs_mkdir_at(root,root,directories[i],0755,0));
    assert(!kernel_tmpfs_create(&heap,0,NULL,&first));
    assert(!kernel_vfs_path_resolve(root,root,"/instance",1,&covered));
    assert(!kernel_vfs_mount_attach(first,covered)&&!kernel_vfs_path_release(&covered));
    assert(!kernel_vfs_path_resolve(root,root,"/instance",1,&source));
    assert(!kernel_vfs_mkdir_at(source,root,"child",0755,0));
    struct kernel_vfs_file file={0};
    assert(!kernel_vfs_create_at(source,root,"data",0644,&file,0));
    size_t done=0;assert(!kernel_vfs_pwrite(&file,0,"ok",2,&done)&&done==2);
    assert(!kernel_vfs_close(&file));
    assert(!kernel_vfs_create_at(root,root,"/single",0644,&file,0)&&!kernel_vfs_close(&file));
    assert(!kernel_vfs_path_resolve(source,root,"data",1,&path));
    assert(!kernel_vfs_path_resolve(root,root,"/single",1,&covered));
    assert(!kernel_vfs_bind_mount(path,covered,0));
    struct kernel_vfs_stat original,bound;
    assert(!kernel_vfs_path_stat(path,&original));
    assert(!kernel_vfs_stat_at(root,root,"/single",1,&bound)&&original.dev==bound.dev&&original.ino==bound.ino);
    assert(kernel_vfs_path_resolve(root,root,"/single/",1,&held)==-KERNEL_ENOTDIR);
    assert(!kernel_vfs_path_release(&path)&&!kernel_vfs_path_release(&covered));
    assert(!kernel_tmpfs_create(&heap,0,NULL,&second));
    assert(!kernel_vfs_path_resolve(source,root,"child",1,&covered));
    assert(!kernel_vfs_mount_attach(second,covered)&&!kernel_vfs_path_release(&covered));
    assert(!kernel_vfs_path_resolve(source,root,"child",1,&nested));
    assert(!kernel_vfs_create_at(nested,root,"marker",0644,&file,0)&&!kernel_vfs_close(&file));
    assert(!kernel_vfs_path_resolve(root,root,"/copy",1,&covered));
    assert(!kernel_vfs_bind_mount(source,covered,0)&&!kernel_vfs_path_release(&covered));
    assert(!kernel_vfs_path_resolve(root,root,"/copy",1,&copy));
    assert(kernel_vfs_path_resolve(copy,root,"child/marker",1,&path)==-KERNEL_ENOENT);
    assert(!kernel_vfs_path_resolve(root,root,"/failed",1,&covered));
    struct kernel_heap_statistics before,after;
    kernel_heap_get_statistics(&heap,&before);
    allocation_calls=0;allocation_fail_at=4;
    assert(kernel_vfs_bind_mount(source,covered,1)==-KERNEL_ENOMEM&&allocation_calls==4);
    allocation_fail_at=0;kernel_heap_get_statistics(&heap,&after);
    assert(before.live_allocations==after.live_allocations);
    assert(!covered->mounted_here&&!kernel_vfs_path_release(&covered));
    assert(!kernel_vfs_path_resolve(root,root,"/tree",1,&covered));
    assert(!kernel_vfs_bind_mount(source,covered,1)&&!kernel_vfs_path_release(&covered));
    assert(!kernel_vfs_path_resolve(root,root,"/tree",1,&tree));
    assert(!kernel_vfs_path_resolve(tree,root,"child/marker",1,&held));
    assert(!kernel_vfs_umount(nested,0)&&!kernel_vfs_path_release(&nested));
    assert(!kernel_vfs_umount(source,0)&&!kernel_vfs_path_release(&source));
    assert(!kernel_vfs_path_resolve(copy,root,"data",1,&path));
    assert(!kernel_vfs_path_stat(path,&bound)&&original.dev==bound.dev&&original.ino==bound.ino);
    assert(!kernel_vfs_path_release(&path));
    assert(!kernel_vfs_umount(tree,2)&&!kernel_vfs_path_release(&tree));
    assert(!kernel_vfs_path_open(held,&file) && file.path==held && !file.location_owner);
    assert(!kernel_vfs_close(&file));
    assert(!kernel_vfs_path_release(&held));
    assert(!kernel_vfs_umount(copy,0)&&!kernel_vfs_path_release(&copy));
    assert(!kernel_vfs_path_resolve(root,root,"/single",1,&path));
    assert(!kernel_vfs_path_open(path,&file) && file.path==path && !file.location_owner);
    assert(!kernel_vfs_umount(path,2)&&!kernel_vfs_path_release(&path));
    char bytes[3]={0};struct kernel_vfs_read_options miss={0};
    assert(!kernel_vfs_pread(&file,0,bytes,2,&done,&miss)&&done==2&&!strcmp(bytes,"ok"));
    assert(!kernel_vfs_close(&file)&&!kernel_vfs_path_release(&root));
}
static const struct kernel_vfs_backend *cleanup_original;
static unsigned cleanup_attempts;
static int failing_view_unmount(struct kernel_vfs_mount *mount)
{
    cleanup_attempts++;
    if (cleanup_attempts==1) return -KERNEL_EIO;
    return cleanup_original->unmount(mount);
}
static void mount_cleanup_failure(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_path *root=0,*covered=0,*child=0;
    struct kernel_vfs_mount *memory=0;
    assert(!kernel_vfs_path_root(mount,&heap,&root));
    assert(!kernel_vfs_mkdir_at(root,root,"/cleanup",0755,0));
    assert(!kernel_vfs_path_resolve(root,root,"/cleanup",1,&covered));
    assert(!kernel_tmpfs_create(&heap,0,NULL,&memory));
    struct kernel_vfs_instance *instance=memory->private_data;
    struct kernel_vfs_backend failing=*instance->ops;cleanup_original=instance->ops;
    failing.unmount=failing_view_unmount;instance->ops=&failing;
    assert(!kernel_vfs_mount_attach(memory,covered));
    assert(!kernel_vfs_path_resolve(root,root,"/cleanup",1,&child));
    assert(!kernel_vfs_umount(child,2)&&!kernel_vfs_path_release(&child));
    assert(kernel_vfs_reap_mounts()==-KERNEL_EIO&&cleanup_attempts==1);
    assert(!kernel_vfs_reap_mounts()&&cleanup_attempts==1);
    assert(!kernel_vfs_cleanup_pending()&&cleanup_attempts==2);
    /* A synchronous caller keeps only the actual failed cleanup handle. */
    memory=NULL;
    assert(!kernel_tmpfs_create(&heap,0,NULL,&memory));
    instance=memory->private_data;instance->ops=&failing;cleanup_attempts=0;
    assert(kernel_vfs_unmount(memory)==-KERNEL_EIO&&memory->private_data&&memory->retired);
    assert(!kernel_vfs_unmount(memory)&&cleanup_attempts==2);
    assert(!kernel_vfs_path_release(&covered)&&!kernel_vfs_path_release(&root));
}
static unsigned detached_sync_calls,visible_sync_calls;
static int detached_sync(struct kernel_vfs_mount *mount)
{ (void)mount;detached_sync_calls++;return 0; }
static int visible_sync(struct kernel_vfs_mount *mount)
{ (void)mount;visible_sync_calls++;return 0; }
static void mount_detached_sync(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_path *root=NULL,*covered=NULL,*child=NULL,*alias=NULL;
    struct kernel_vfs_mount *memory=NULL;
    assert(!kernel_vfs_path_root(mount,&heap,&root));
    struct kernel_vfs_instance *visible=mount->private_data;
    const struct kernel_vfs_backend *original=visible->ops;
    struct kernel_vfs_backend visible_observer=*original;
    visible_observer.sync_filesystem=visible_sync;visible->ops=&visible_observer;
    assert(!kernel_vfs_mkdir_at(root,root,"sync-alias",0755,0));
    assert(!kernel_vfs_path_resolve(root,root,"sync-alias",1,&covered));
    assert(!kernel_vfs_bind_mount(root,covered,0)&&!kernel_vfs_path_release(&covered));
    assert(!kernel_vfs_path_resolve(root,root,"sync-alias",1,&alias));
    assert(!kernel_vfs_mkdir_at(root,root,"detached-sync",0755,0));
    assert(!kernel_vfs_path_resolve(root,root,"detached-sync",1,&covered));
    assert(!kernel_tmpfs_create(&heap,0,NULL,&memory));
    struct kernel_vfs_instance *instance=memory->private_data;
    struct kernel_vfs_backend observed=*instance->ops;
    observed.sync_filesystem=detached_sync;instance->ops=&observed;
    assert(!kernel_vfs_mount_attach(memory,covered));
    assert(!kernel_vfs_path_resolve(root,root,"detached-sync",1,&child));
    assert(!kernel_vfs_umount(child,2));
    struct kernel_vfs_file file={0};size_t done;
    assert(!kernel_vfs_create_at(child,root,"after-detach",0600,&file,0));
    assert(!kernel_vfs_pwrite(&file,0,"sync",4,&done)&&done==4);
    kernel_vfs_sync_all(root);assert(detached_sync_calls==1&&visible_sync_calls==1);
    detached_sync_calls=visible_sync_calls=0;plain_allocation_fail=1;
    kernel_vfs_sync_all(root);assert(!plain_allocation_fail&&detached_sync_calls==1&&visible_sync_calls==1);
    assert(!kernel_vfs_close(&file)&&!kernel_vfs_path_release(&child)&&!kernel_vfs_reap_mounts());
    assert(!kernel_vfs_umount(alias,0)&&!kernel_vfs_path_release(&alias));
    assert(!kernel_vfs_path_release(&covered)&&!kernel_vfs_path_release(&root));visible->ops=original;
}

static void *publish_constructor(void *argument)
{
    mm_test_attach(1);delayed_constructor=1;
    assert(!kernel_tmpfs_create(&heap,0,NULL,argument));
    __atomic_store_n(&constructor_done,1,__ATOMIC_RELEASE);return NULL;
}
static int publish_root_sync(struct kernel_vfs_mount *mount)
{ (void)mount;publish_sync_calls[0]++;return 0; }
static int publish_limit_sync(struct kernel_vfs_mount *mount)
{ (void)mount;publish_sync_calls[1]++;return 0; }
static void mount_sync_publication(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_mount *late=NULL,*limit=NULL;
    pthread_t actor;assert(!pthread_create(&actor,NULL,publish_constructor,&late));
    while (!__atomic_load_n(&constructor_entered,__ATOMIC_ACQUIRE)) sched_yield();
    /* late 已取得较早 id，但还未发布；limit 使该 id 位于本次 sync 上界内。 */
    assert(!kernel_tmpfs_create(&heap,0,NULL,&limit));
    struct kernel_vfs_instance *visible=mount->private_data,*last=limit->private_data;
    const struct kernel_vfs_backend *original=visible->ops;
    struct kernel_vfs_backend root_observer=*original,limit_observer=*last->ops;
    root_observer.sync_filesystem=publish_root_sync;limit_observer.sync_filesystem=publish_limit_sync;
    visible->ops=&root_observer;last->ops=&limit_observer;
    struct kernel_vfs_path *root=NULL;assert(!kernel_vfs_path_root(mount,&heap,&root));
    publish_during_snapshot=1;kernel_vfs_sync_all(root);
    assert(!pthread_join(actor,NULL)&&!publish_during_snapshot);
    assert(publish_sync_calls[0]==1&&publish_sync_calls[1]==1&&publish_sync_calls[2]==1);
    assert(!kernel_vfs_unmount(late)&&!kernel_vfs_unmount(limit));
    assert(!kernel_vfs_path_release(&root));visible->ops=original;
}
static void mount_deep_views(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_path *root=NULL,*covered=NULL,*source=NULL,*cursor=NULL,*target=NULL;
    struct kernel_vfs_mount *memory=NULL;
    assert(!kernel_vfs_path_root(mount,&heap,&root));
    assert(!kernel_vfs_mkdir_at(root,root,"deep-source",0755,0)&&!kernel_vfs_mkdir_at(root,root,"deep-target",0755,0));
    assert(!kernel_vfs_path_resolve(root,root,"deep-source",1,&covered));
    assert(!kernel_tmpfs_create(&heap,0,NULL,&memory)&&!kernel_vfs_mount_attach(memory,covered));
    assert(!kernel_vfs_path_release(&covered)&&!kernel_vfs_path_root(memory,&heap,&source));
    cursor=source;assert(!kernel_vfs_path_acquire(cursor));
    for (unsigned depth=0;depth<64;depth++) {
        struct kernel_vfs_mount *next=NULL;struct kernel_vfs_path *next_root=NULL;
        assert(!kernel_tmpfs_create(&heap,0,NULL,&next)&&!kernel_vfs_mount_attach(next,cursor));
        assert(!kernel_vfs_path_root(next,&heap,&next_root)&&!kernel_vfs_path_release(&cursor));cursor=next_root;
    }
    assert(!kernel_vfs_path_release(&cursor));
    assert(!kernel_vfs_path_resolve(root,root,"deep-target",1,&target));
    struct kernel_heap_statistics before,after;kernel_heap_get_statistics(&heap,&before);
    allocation_calls=0;allocation_fail_at=32;
    assert(kernel_vfs_bind_mount(source,target,1)==-KERNEL_ENOMEM&&allocation_calls==32);
    allocation_fail_at=0;kernel_heap_get_statistics(&heap,&after);
    assert(before.live_allocations==after.live_allocations&&!target->mounted_here);
    assert(!kernel_vfs_bind_mount(source,target,1));
    struct kernel_vfs_path *copy=target->mounted_here->root_path;
    assert(!kernel_vfs_path_acquire(copy)&&!kernel_vfs_umount(copy,2)&&!kernel_vfs_path_release(&copy));
    assert(!kernel_vfs_umount(source,2)&&!kernel_vfs_path_release(&source)&&!kernel_vfs_reap_mounts());
    assert(!kernel_vfs_path_release(&target)&&!kernel_vfs_path_release(&root));
}
static struct kernel_open_file_description *chain_backing;
static const struct kernel_vfs_backend *chain_original;
static unsigned chain_released[2];
static int chain_parent_unmount(struct kernel_vfs_mount *mount)
{
    chain_released[0]++;
    assert(!kernel_open_file_release(&chain_backing)&&!chain_backing);
    return chain_original->unmount(mount);
}
static int chain_backing_unmount(struct kernel_vfs_mount *mount)
{ chain_released[1]++;return chain_original->unmount(mount); }
static void mount_cleanup_chain(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_path *root=NULL,*covered=NULL,*a=NULL,*b=NULL;
    struct kernel_vfs_mount *first=NULL,*second=NULL;
    assert(!kernel_vfs_path_root(mount,&heap,&root));
    assert(!kernel_vfs_mkdir_at(root,root,"chain-a",0755,0)&&!kernel_vfs_mkdir_at(root,root,"chain-b",0755,0));
    assert(!kernel_tmpfs_create(&heap,0,NULL,&first)&&!kernel_tmpfs_create(&heap,0,NULL,&second));
    struct kernel_vfs_instance *ai=first->private_data,*bi=second->private_data;
    chain_original=ai->ops;
    struct kernel_vfs_backend ao=*chain_original,bo=*chain_original;
    ao.unmount=chain_parent_unmount;bo.unmount=chain_backing_unmount;ai->ops=&ao;bi->ops=&bo;
    assert(!kernel_vfs_path_resolve(root,root,"chain-a",1,&covered));
    assert(!kernel_vfs_mount_attach(first,covered)&&!kernel_vfs_path_release(&covered));
    assert(!kernel_vfs_path_resolve(root,root,"chain-b",1,&covered));
    assert(!kernel_vfs_mount_attach(second,covered)&&!kernel_vfs_path_release(&covered));
    assert(!kernel_vfs_path_resolve(root,root,"chain-a",1,&a)&&!kernel_vfs_path_resolve(root,root,"chain-b",1,&b));
    opened(second,"backing",0600,&chain_backing);
    assert(!kernel_vfs_umount(b,2)&&!kernel_vfs_path_release(&b));
    assert(!kernel_vfs_umount(a,2)&&!kernel_vfs_path_release(&a));
    assert(!kernel_vfs_reap_mounts()&&chain_released[0]==1&&chain_released[1]==1&&!chain_backing);
    assert(!kernel_vfs_path_release(&root));
}
static unsigned sync_owner_entered,sync_owner_done;
static int sync_owner_result;
static int snapshot_owner_sync(struct kernel_vfs_mount *mount)
{
    (void)mount;__atomic_store_n(&sync_owner_entered,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&sync_owner_done,__ATOMIC_ACQUIRE)) sched_yield();
    return 0;
}
static unsigned backend_sync_calls;
static int fail_second_sync(struct kernel_vfs_mount *mount)
{
    if (backend_sync_calls++ == 1) {
        kernel_vfs_record_mount_writeback_error(mount,-KERNEL_EIO);
        return -KERNEL_EIO;
    }
    return 0;
}
static void mount_sync_rootless(void)
{
    struct kernel_vfs_mount *mount=NULL;
    assert(!kernel_tmpfs_create(&heap,0,NULL,&mount));
    struct kernel_vfs_instance *instance=mount->private_data;
    const struct kernel_vfs_backend *original=instance->ops;
    struct kernel_vfs_backend observer=*original;
    observer.sync_filesystem=fail_second_sync;
    instance->ops=&observer;
    assert(!mount->root_dentry&&!mount->root_path);
    allocation_calls=0;allocation_fail_at=1;
    int result=kernel_vfs_sync_mount(mount,NULL);
    assert(!result&&backend_sync_calls==1);
    uint64_t observed=0;
    assert(kernel_vfs_sync_mount(mount,NULL)==-KERNEL_EIO);
    assert(kernel_vfs_sync_mount(mount,&observed)==-KERNEL_EIO&&observed==1);
    assert(!kernel_vfs_sync_mount(mount,&observed)&&backend_sync_calls==4);
    allocation_fail_at=0;
    assert(!result&&!allocation_calls&&!mount->root_dentry&&!mount->root_path);
    instance->ops=original;
    assert(!kernel_vfs_unmount(mount));
}
static int64_t open_sync_root(struct kernel_files *files,struct kernel_vfs_mount *mount)
{
    struct kernel_open_file_description *file=NULL;
    uint32_t fd;
    int error;
    assert(!kernel_open_file_create(&heap,mount,"/",&file,&error)&&!error);
    assert(!kernel_files_find_free_fd(files,&fd,&error)&&!error);
    assert(!kernel_files_install_new_owned_at(files,fd,0,&file));
    return fd;
}
static struct kernel_vfs_mount *writable_overlay(struct kernel_vfs_mount *backing,
    const char *const *fixtures)
{
    struct kernel_vfs_path *root=NULL,*lower=NULL;
    struct kernel_overlay_layers layers={.lower=&lower,.count=1};
    struct kernel_vfs_mount *overlay=NULL;
    assert(!kernel_vfs_path_root(backing,&heap,&root));
    assert(!kernel_vfs_mkdir_at(root,root,"lower",0755,0));
    assert(!kernel_vfs_mkdir_at(root,root,"upper",0755,0));
    assert(!kernel_vfs_mkdir_at(root,root,"work",0755,0));
    for (;fixtures && *fixtures;fixtures++) {
        struct kernel_vfs_file file={0};
        assert(!kernel_vfs_create_at(root,root,*fixtures,0644,&file,0));
        assert(!kernel_vfs_close(&file));
    }
    assert(!kernel_vfs_path_resolve(root,root,"lower",1,&lower));
    assert(!kernel_vfs_path_resolve(root,root,"upper",1,&layers.upper));
    assert(!kernel_vfs_path_resolve(root,root,"work",1,&layers.work));
    {
        KERNEL_LOCK_SCOPE(topology);
        kernel_vfs_mount_topology_lock(&topology);
        assert(!kernel_overlay_mount(&heap,0,kernel_credentials_current(),&layers,&overlay));
    }
    assert(!kernel_vfs_path_release(&lower)&&!kernel_vfs_path_release(&layers.upper));
    assert(!kernel_vfs_path_release(&layers.work)&&!kernel_vfs_path_release(&root));
    return overlay;
}
static void mount_sync_overlay(struct kernel_vfs_mount *backing)
{
    struct kernel_vfs_mount *overlay=writable_overlay(backing,NULL);
    struct kernel_files files={0};
    assert(!kernel_files_create(&files,&heap));
    int64_t a=open_sync_root(&files,overlay),b=open_sync_root(&files,overlay);
    int64_t upper=open_sync_root(&files,backing),alias,result;
    assert(!kernel_files_dup(&files,a,&alias)&&alias>=0);

    /* Forward a current flush failure without replaying the upper's history. */
    struct kernel_vfs_instance *instance=backing->private_data;
    const struct kernel_vfs_backend *original=instance->ops;
    struct kernel_vfs_backend observer=*original;
    observer.sync_filesystem=fail_second_sync;
    instance->ops=&observer;
    assert(!kernel_files_syncfs(&files,a,&result)&&!result);
    assert(!kernel_files_syncfs(&files,a,&result)&&result==-KERNEL_EIO);
    assert(!kernel_files_syncfs(&files,alias,&result)&&backend_sync_calls==3);
    assert(!result);
    assert(!kernel_files_syncfs(&files,b,&result)&&!result);
    instance->ops=original;
    assert(!kernel_files_syncfs(&files,upper,&result)&&result==-KERNEL_EIO);
    assert(!kernel_files_syncfs(&files,upper,&result)&&!result);

    /* The overlay's own error cursor is per open description. */
    kernel_vfs_record_mount_writeback_error(overlay,-KERNEL_ENOSPC);
    int64_t fresh=open_sync_root(&files,overlay);
    assert(!kernel_files_syncfs(&files,a,&result)&&result==-KERNEL_ENOSPC);
    assert(!kernel_files_syncfs(&files,alias,&result)&&!result);
    assert(!kernel_files_syncfs(&files,b,&result)&&result==-KERNEL_ENOSPC);
    assert(!kernel_files_syncfs(&files,fresh,&result)&&!result);
    assert(!kernel_files_release(&files));
    assert(!kernel_vfs_unmount(overlay));
}
static uint64_t overlay_inode(struct kernel_vfs_path *root,const char *name,int expected)
{
    struct kernel_vfs_path *path=NULL;
    assert(kernel_vfs_path_resolve(root,root,name,1,&path)==expected);
    if (expected) return 0;
    uint64_t number=kernel_vfs_path_inode(path);
    assert(!kernel_vfs_path_release(&path));
    return number;
}
static void lower_rename_failures(void)
{
    struct kernel_vfs_mount *backing=NULL;
    assert(!kernel_tmpfs_create(&heap,0,"nr_inodes=7",&backing));
    const char *names[]={"lower/src","lower/dst","filler",NULL};
    struct kernel_vfs_mount *overlay=writable_overlay(backing,names);
    struct kernel_vfs_path *root=NULL,*view=NULL;
    assert(!kernel_vfs_path_root(backing,&heap,&root));
    assert(!kernel_vfs_path_root(overlay,&heap,&view));
    uint64_t before=overlay_inode(view,"src",0),victim=overlay_inode(view,"dst",0);
    /* No free inode: fail copy-up without publishing a partial file. */
    assert(kernel_vfs_rename_at(view,view,view,"src","dst",1)==-KERNEL_EEXIST);
    assert(kernel_vfs_rename_at(view,view,view,"src","dst",0)==-KERNEL_ENOSPC);
    overlay_inode(root,"upper/src",-KERNEL_ENOENT);
    assert(overlay_inode(view,"src",0)==before && overlay_inode(view,"dst",0)==victim);

    /* One inode allows a complete copy, but no marker. Both the absent
     * and lower-only destination must retain their original visibility. */
    assert(!kernel_vfs_unlink_at(root,root,"filler",0));
    assert(kernel_vfs_rename_at(view,view,view,"src","dst",0)==-KERNEL_ENOSPC);
    assert(overlay_inode(root,"upper/src",0));
    assert(kernel_vfs_rename_at(view,view,view,"src","missing",0)==-KERNEL_ENOSPC);
    overlay_inode(root,"upper/dst",-KERNEL_ENOENT);
    overlay_inode(view,"missing",-KERNEL_ENOENT);
    assert(overlay_inode(view,"src",0)==before && overlay_inode(view,"dst",0)==victim);
    assert(!kernel_vfs_path_release(&root) && !kernel_vfs_path_release(&view));
    assert(!kernel_vfs_unmount(overlay) && !kernel_vfs_unmount(backing));
}
static void mount_rename_overlay(void)
{
    lower_rename_failures();
    struct kernel_vfs_mount *backing=NULL;
    assert(!kernel_tmpfs_create(&heap,0,"nr_inodes=8",&backing));
    const char *names[]={"lower/src","upper/src","upper/dst","filler",NULL};
    struct kernel_vfs_mount *overlay=writable_overlay(backing,names);
    struct kernel_vfs_path *root=NULL,*view=NULL;
    assert(!kernel_vfs_path_root(backing,&heap,&root));
    assert(!kernel_vfs_path_root(overlay,&heap,&view));
    struct kernel_vfs_path *src=NULL,*dst=NULL;
    assert(!kernel_vfs_path_resolve(view,view,"src",1,&src));
    assert(!kernel_vfs_path_resolve(view,view,"dst",1,&dst));
    uint64_t before=kernel_vfs_path_inode(src),victim=kernel_vfs_path_inode(dst);
    /* The marker allocation fails before either name or link count changes. */
    assert(kernel_vfs_rename_at(view,view,view,"src","dst",0)==-KERNEL_ENOSPC);
    assert(overlay_inode(view,"src",0)==before && overlay_inode(view,"dst",0)==victim);
    struct kernel_vfs_stat st;
    assert(!kernel_vfs_path_stat(dst,&st) && st.nlink==1);
    assert(!kernel_vfs_unlink_at(root,root,"filler",0));

    /* A post-publication sync failure must not leave the overlay's cached
     * source and victim at the positions preceding the upper rename. */
    struct kernel_vfs_instance *instance=backing->private_data;
    const struct kernel_vfs_backend *original=instance->ops;
    struct kernel_vfs_backend observer=*original;
    observer.sync_metadata=fail_second_sync;
    instance->ops=&observer;
    instance->sync_flags=VFS_MS_DIRSYNC;
    backend_sync_calls=1;
    assert(kernel_vfs_rename_at(view,view,view,"src","dst",0)==-KERNEL_EIO);
    assert(backend_sync_calls==2);
    instance->sync_flags=0;
    instance->ops=original;
    assert(overlay_inode(view,"dst",0)==before);
    overlay_inode(view,"src",-KERNEL_ENOENT);
    assert(!kernel_vfs_path_stat(dst,&st) && !st.nlink);
    assert(!kernel_vfs_path_release(&dst) && !kernel_vfs_path_release(&src));
    assert(!kernel_vfs_path_release(&root) && !kernel_vfs_path_release(&view));
    assert(!kernel_vfs_unmount(overlay) && !kernel_vfs_unmount(backing));
}
static void *snapshot_unmount(void *argument)
{
    mm_test_attach(1);
    struct kernel_vfs_path *root=argument,*child=NULL;
    while (!__atomic_load_n(&sync_owner_entered,__ATOMIC_ACQUIRE)) sched_yield();
    assert(!kernel_vfs_path_resolve(root,root,"snapshot-owner",1,&child));
    sync_owner_result=kernel_vfs_umount(child,0);
    assert(!kernel_vfs_path_release(&child));__atomic_store_n(&sync_owner_done,1,__ATOMIC_RELEASE);return NULL;
}
static void mount_sync_owner(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_path *root=NULL,*covered=NULL,*child=NULL;
    struct kernel_vfs_mount *memory=NULL;
    assert(!kernel_vfs_path_root(mount,&heap,&root)&&!kernel_vfs_mkdir_at(root,root,"snapshot-owner",0755,0));
    assert(!kernel_vfs_path_resolve(root,root,"snapshot-owner",1,&covered));
    assert(!kernel_tmpfs_create(&heap,0,NULL,&memory)&&!kernel_vfs_mount_attach(memory,covered));
    assert(!kernel_vfs_path_release(&covered));
    struct kernel_vfs_instance *instance=mount->private_data;
    const struct kernel_vfs_backend *original=instance->ops;
    struct kernel_vfs_backend observer=*original;observer.sync_filesystem=snapshot_owner_sync;instance->ops=&observer;
    pthread_t actor;assert(!pthread_create(&actor,NULL,snapshot_unmount,root));
    kernel_vfs_sync_all(root);
    assert(!pthread_join(actor,NULL)&&sync_owner_result==-KERNEL_EBUSY);instance->ops=original;
    assert(!kernel_vfs_path_resolve(root,root,"snapshot-owner",1,&child));
    assert(!kernel_vfs_umount(child,0)&&!kernel_vfs_path_release(&child)&&!kernel_vfs_reap_mounts());
    assert(!kernel_vfs_path_release(&root));
}
#include "mount_move_cases.h"
static unsigned unmount_resize_fail,unmount_resize_calls;
extern enum kernel_heap_status __real_kernel_heap_resize(struct kernel_heap *,void *,size_t,void **);
enum kernel_heap_status __wrap_kernel_heap_resize(struct kernel_heap *h,void *old,size_t bytes,void **out)
{
    if(unmount_resize_fail && ++unmount_resize_calls==unmount_resize_fail)return KERNEL_HEAP_STATUS_EMPTY;
    return __real_kernel_heap_resize(h,old,bytes,out);
}
static atomic_int prepare_entered,prepare_resume;
static int paused_prepare(struct kernel_vfs_mount *m)
{
    (void)m;atomic_store(&prepare_entered,1);
    while(!atomic_load(&prepare_resume))sched_yield();
    return 0;
}
struct unmount_actor {struct kernel_vfs_path *root;int result;};
static void *unmount_actor(void *argument)
{
    struct unmount_actor *a=argument;mm_test_attach(1);a->result=kernel_vfs_umount(a->root,0);return NULL;
}
static void mount_propagation(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_path *root=NULL,*group=NULL,*target=NULL,*point=NULL,*slave=NULL;
    assert(!kernel_vfs_path_root(mount,&heap,&root));
    const char *dirs[]={"/group","/peer","/slave"};
    for(unsigned i=0;i<3;i++)assert(!kernel_vfs_mkdir_at(root,root,dirs[i],0755,0));
    struct kernel_vfs_mount *base=NULL;assert(!kernel_tmpfs_create(&heap,0,NULL,&base));
    assert(!kernel_vfs_path_resolve(root,root,"/group",1,&target));
    assert(!kernel_vfs_mount_attach(base,target)&&!kernel_vfs_path_release(&target));
    assert(!kernel_vfs_path_resolve(root,root,"/group",1,&group));
    assert(!kernel_vfs_mkdir_at(group,root,"point",0755,0));
    assert(!kernel_vfs_change_propagation(group,1048576,0));uint64_t id=base->propagation_group;
    for(unsigned i=1;i<3;i++) {
        assert(!kernel_vfs_path_resolve(root,root,dirs[i],1,&target));
        assert(!kernel_vfs_bind_mount(group,target,0)&&!kernel_vfs_path_release(&target));
    }
    assert(!kernel_vfs_path_resolve(root,root,"/slave",1,&slave));
    assert(!kernel_vfs_change_propagation(slave,524288,0));
    struct kernel_vfs_mount *down=slave->file.mount;
    assert(down->master && down->master->propagation_group==id&&!down->propagation_group);
    assert(!kernel_vfs_path_resolve(root,root,"/group/point",1,&point));
    for(unsigned attempt=0;attempt<4;attempt++) {
        struct kernel_vfs_mount *payload=NULL;assert(!kernel_tmpfs_create(&heap,0,NULL,&payload));
        struct kernel_vfs_path *prime=NULL;assert(!kernel_vfs_path_root(payload,&heap,&prime));
        struct kernel_heap_statistics before,after;kernel_heap_get_statistics(&heap,&before);
        allocation_calls=0;allocation_fail_at=attempt? (attempt==1?1:attempt==2?2:4):0;
        plain_allocation_fail=attempt==0;
        int error=kernel_vfs_mount_attach(payload,point);
        allocation_fail_at=plain_allocation_fail=0;
        assert(error==-KERNEL_ENOMEM && !payload->propagation_group && !payload->first_slave);
        assert(!point->mounted_here && base->propagation_group==id && base->peer_next!=base &&
            down->master && down->master->propagation_group==id);
        assert(!kernel_vfs_reap_mounts());kernel_heap_get_statistics(&heap,&after);
        assert(before.live_allocations==after.live_allocations);
        assert(!kernel_vfs_path_release(&prime)&&!kernel_vfs_unmount(payload));
    }
    /* Replace a slave receiver with another filesystem. A normal propagated
     * unmount must close both views before preparing either backend. */
    assert(!kernel_vfs_change_propagation(slave,262144,0));
    struct kernel_vfs_path *peer=NULL,*selected=NULL,*receiver=NULL;
    assert(!kernel_vfs_path_resolve(root,root,"/peer",1,&peer));
    assert(!kernel_vfs_change_propagation(peer,524288,0));
    struct kernel_vfs_mount *payload=NULL,*replacement=NULL;
    assert(!kernel_tmpfs_create(&heap,0,NULL,&payload)&&!kernel_vfs_mount_attach(payload,point));
    assert(!kernel_vfs_path_resolve(root,root,"/group/point",1,&selected));
    assert(!kernel_vfs_path_resolve(root,root,"/peer/point",1,&receiver));
    assert(!kernel_vfs_umount(receiver,0)&&!kernel_vfs_path_release(&receiver));
    assert(!kernel_vfs_path_resolve(root,root,"/peer/point",1,&receiver));
    assert(!kernel_tmpfs_create(&heap,0,NULL,&replacement)&&!kernel_vfs_mount_attach(replacement,receiver));
    assert(!kernel_vfs_path_release(&receiver));
    struct kernel_vfs_instance *instance=payload->private_data;
    unmount_resize_calls=0;unmount_resize_fail=2;
    assert(kernel_vfs_umount(selected,0)==-KERNEL_ENOMEM);unmount_resize_fail=0;
    assert(!instance->quiescing&&!(selected->references&VFS_PATH_CLOSING));
    const struct kernel_vfs_backend *original=instance->ops;
    struct kernel_vfs_backend paused=*original;paused.prepare_unmount=paused_prepare;instance->ops=&paused;
    struct unmount_actor request={.root=selected};pthread_t controller;
    assert(!pthread_create(&controller,NULL,unmount_actor,&request));
    while(!atomic_load(&prepare_entered))sched_yield();
    int borrowed=kernel_vfs_path_resolve(root,root,"/peer/point",1,&receiver);
    assert(borrowed==-KERNEL_EBUSY&&!receiver);
    atomic_store(&prepare_resume,1);assert(!pthread_join(controller,NULL)&&!request.result);
    instance->ops=original;
    assert(!kernel_vfs_path_release(&selected)&&!kernel_vfs_path_release(&peer));
    assert(!kernel_vfs_path_release(&point)&&!kernel_vfs_path_release(&slave)&&!kernel_vfs_path_release(&group));
    assert(!kernel_vfs_path_resolve(root,root,"/group",1,&group));
    assert(!kernel_vfs_change_propagation(group,262144,1)&&!kernel_vfs_path_release(&group));
    for(unsigned i=0;i<3;i++) {
        assert(!kernel_vfs_path_resolve(root,root,dirs[i],1,&target));
        assert(!kernel_vfs_umount(target,2)&&!kernel_vfs_path_release(&target));
    }
    assert(!kernel_vfs_path_release(&root));
    puts("PASS propagation: shared/slave identities, four mount OOM stages, pre-prepare unmount OOM, concurrent borrow refusal and exact final owners");
}
static void mount_tree_api(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_path *root=NULL,*point=NULL,*source=NULL,*copy=NULL;
    assert(!kernel_vfs_path_root(mount,&heap,&root));
    assert(!kernel_vfs_mkdir_at(root,root,"/api-source",0755,0));
    assert(!kernel_vfs_mkdir_at(root,root,"/api-target",0755,0));
    struct kernel_vfs_mount *base=NULL;assert(!kernel_tmpfs_create(&heap,0,NULL,&base));
    assert(!kernel_vfs_path_resolve(root,root,"/api-source",1,&point));
    assert(!kernel_vfs_mount_attach(base,point)&&!kernel_vfs_path_release(&point));
    assert(!kernel_vfs_path_resolve(root,root,"/api-source",1,&source));
    struct kernel_heap_statistics before,after;kernel_heap_get_statistics(&heap,&before);
    allocation_calls=0;allocation_fail_at=1;
    assert(kernel_vfs_clone_tree(source,1,&copy)==-KERNEL_ENOMEM&&!copy);
    allocation_fail_at=0;kernel_heap_get_statistics(&heap,&after);
    assert(before.live_allocations==after.live_allocations);
    assert(!kernel_vfs_clone_tree(source,1,&copy));
    struct kernel_vfs_mount *tree=kernel_vfs_path_mount(copy);
    struct kernel_open_file_description *file=NULL;
    assert(!kernel_open_file_create_path(&heap,copy,tree,&file));
    assert(!kernel_open_file_acquire(file));
    struct kernel_open_file_description *borrow=file;
    assert(!kernel_open_file_release(&file)&&borrow&&tree->detached_tree);
    /* A single view needs no temporary array. The namespace root includes
     * the attached child, so recursive allocation failure must change neither. */
    plain_allocation_fail=1;
    assert(!kernel_vfs_set_mount_attributes(copy,2,0,0,1) && plain_allocation_fail);
    assert(kernel_vfs_set_mount_attributes(root,1,0,0,1)==-KERNEL_ENOMEM && !plain_allocation_fail);
    assert(!mount->read_only && !base->read_only && !tree->read_only);
    assert(!kernel_vfs_set_mount_attributes(copy,1|2|4|8,0,0,1)&&tree->read_only&&!base->read_only);
    assert(!kernel_vfs_set_mount_attributes(copy,0,1,0,1));
    assert(!kernel_vfs_change_propagation(source,1048576,0));
    assert(!kernel_vfs_move_mount(source,copy,0x100U)&&tree->propagation_group==base->propagation_group);
    assert(!kernel_vfs_path_resolve(root,root,"/api-target",1,&point));
    assert(!kernel_vfs_move_mount(copy,point,0)&&!tree->detached_tree);
    assert(!kernel_vfs_path_release(&point)&&!kernel_open_file_release(&borrow));
    assert(!kernel_vfs_umount(copy,2)&&!kernel_vfs_path_release(&copy));
    /* A configuration retains the instance but does not pin the mounted
     * path or join its peer group. A sync borrow can outlive the context. */
    struct kernel_vfs_mount *picked=NULL;
    assert(!kernel_vfs_pick_view(source,&picked));
    assert(!picked->parent && !picked->root_path && !picked->propagation_group);
    assert(picked->private_data==base->private_data);
    assert(!kernel_vfs_umount(source,0)&&!kernel_vfs_path_release(&source));
    assert(!kernel_vfs_reconfigure_view(picked,1,1,""));
    assert(kernel_vfs_mount_is_readonly(picked));
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        assert(!kernel_vfs_mount_view_acquire_locked(picked));
    }
    kernel_vfs_drop_picked_view(picked);
    assert(picked->retired && kernel_vfs_mount_is_readonly(picked));
    kernel_vfs_mount_view_release(picked);
    assert(!kernel_vfs_path_release(&root)&&!kernel_vfs_reap_mounts());
    puts("PASS mount-api: detached OFD owners, clone and attribute OOM rollback, view attributes and attach/close cleanup");
}
static void check_mount_namespace(struct kernel_vfs_mount *mount,uint64_t id,struct kernel_vfs_path *top)
{
    struct kernel_vfs_path *observed=NULL;
    KERNEL_LOCK_SCOPE(topology);
    kernel_vfs_mount_topology_lock(&topology);
    assert(kernel_mount_namespace_of_view(mount,&observed)==id && observed==top);
    kernel_lock_scope_release(&topology);
    if (observed) assert(!kernel_vfs_path_release(&observed));
}

static void mount_pivot_owner(void)
{
    struct kernel_vfs_mount *boot=NULL,*next=NULL;
    assert(!kernel_tmpfs_create(&heap,0,NULL,&boot)&&!kernel_tmpfs_create(&heap,0,NULL,&next));
    struct kernel_fs_context fs={0};assert(!kernel_fs_context_create(&fs,boot,&heap));
    struct kernel_vfs_path *old=NULL,*new_root=NULL,*covered=NULL,*put_old=NULL;
    assert(!kernel_vfs_path_root(boot,&heap,&old));
    assert(!kernel_vfs_mkdir_at(old,old,"new",0755,0));
    assert(!kernel_vfs_path_resolve(old,old,"new",1,&covered));
    assert(!kernel_vfs_mount_attach(next,covered)&&!kernel_vfs_path_release(&covered));
    assert(!kernel_vfs_path_resolve(old,old,"new",1,&new_root));
    assert(!kernel_vfs_mkdir_at(new_root,old,"old",0755,0));
    assert(!kernel_vfs_path_resolve(new_root,old,"old",1,&put_old));
    uint64_t ns=kernel_fs_context_namespace_id(&fs);
    check_mount_namespace(boot,ns,old);
    check_mount_namespace(next,ns,old);
    assert(!kernel_vfs_pivot_root(&fs,new_root,put_old));
    check_mount_namespace(boot,ns,new_root);
    check_mount_namespace(next,ns,new_root);
    assert(!kernel_vfs_path_release(&put_old)&&!kernel_vfs_path_release(&old));
    assert(!kernel_vfs_path_resolve(new_root,new_root,"old",1,&old));
    assert(!kernel_vfs_umount(old,0));
    check_mount_namespace(boot,0,NULL);
    assert(!kernel_vfs_path_release(&old));
    assert(!kernel_vfs_unmount(boot));
    assert(!kernel_fs_context_release(&fs));
    check_mount_namespace(next,0,NULL);
    assert(!kernel_vfs_path_release(&new_root)&&!kernel_vfs_reap_mounts());
    puts("PASS pivot-root: independent boot owner does not make an idle old root busy; namespace and external owners drain");
}
static void atime_policy(struct kernel_vfs_mount *mount,struct kernel_vfs_file *file)
{
    struct kernel_vfs_path *root=NULL;assert(!kernel_vfs_path_root(mount,&heap,&root));
    struct kernel_vfs_timespec t[2]={{2,0},{1,0}};struct kernel_vfs_stat stat;
    assert(!kernel_vfs_file_set_times(file,t));
    assert(!kernel_vfs_remount(root,1024,NULL));kernel_vfs_file_accessed(file,0);
    assert(!kernel_vfs_fstat(file,&stat)&&stat.atime.seconds==2);
    assert(!kernel_vfs_remount(root,16777216,NULL));
    kernel_vfs_file_accessed(file,KERNEL_FILES_O_NOATIME);
    assert(!kernel_vfs_fstat(file,&stat)&&stat.atime.seconds==2);
    kernel_vfs_file_accessed(file,0);assert(!kernel_vfs_fstat(file,&stat)&&stat.atime.seconds>2);
    assert(!kernel_vfs_remount(root,0,NULL)&&mount->atime_policy==VFS_ATIME_STRICT);
    assert(!kernel_vfs_remount(root,2097152,NULL)&&!mount->atime_policy);
    struct kernel_vfs_statfs fs;assert(!kernel_vfs_mount_statfs(mount,&fs)&&(fs.flags&4096));
    assert(!kernel_vfs_path_release(&root));
    puts("PASS atime: real inode updates, OFD suppression, remount preservation and statfs");
}
static void namespace_uts(struct kernel_vfs_mount *mount)
{
    struct kernel_namespace *initial=kernel_uts_initial(),*copy=NULL;
    struct kernel_utsname before,after;
    kernel_uts_snapshot(initial,&before);
    struct kernel_heap_statistics baseline,current;
    kernel_heap_get_statistics(&heap,&baseline);
    allocation_calls=0;allocation_fail_at=1;
    assert(kernel_uts_clone(initial,&heap,&copy)==-KERNEL_ENOMEM&&!copy);
    allocation_fail_at=0;
    kernel_heap_get_statistics(&heap,&current);
    assert(baseline.live_allocations==current.live_allocations);
    assert(!kernel_uts_clone(initial,&heap,&copy)&&copy->type==KERNEL_NS_UTS&&copy->id!=initial->id);
    kernel_uts_snapshot(copy,&after);assert(!memcmp(&before,&after,sizeof(before)));
    kernel_uts_name_set(copy,KERNEL_UTS_HOSTNAME,"private-host",12);
    kernel_uts_name_set(copy,KERNEL_UTS_DOMAINNAME,"private.domain",14);
    assert(kernel_uts_name_write(copy,KERNEL_UTS_HOSTNAME,8,"tail",4));
    assert(!kernel_uts_name_write(copy,KERNEL_UTS_HOSTNAME,30,"ignored",7));
    kernel_uts_snapshot(copy,&after);
    assert(!strcmp(after.nodename,"private-tail")&&!strcmp(after.domainname,"private.domain"));
    kernel_uts_snapshot(initial,&after);assert(!memcmp(&before,&after,sizeof(before)));
    struct kernel_open_file_description *file=NULL;
    assert(kernel_namespace_open(copy,&heap,0200000,&file)==-KERNEL_ENOTDIR&&!file);
    const uint32_t writes[]={1,2,01000};
    for(unsigned i=0;i<sizeof(writes)/sizeof(writes[0]);i++)
        assert(kernel_namespace_open(copy,&heap,writes[i],&file)==-KERNEL_EPERM&&!file);
    assert(!kernel_namespace_open(copy,&heap,0,&file)&&kernel_namespace_file(file)==copy);
    uint64_t id=copy->id;
    kernel_namespace_put(copy);copy=NULL;
    assert(kernel_namespace_file(file)->id==id&&kernel_namespace_file(file)->type==KERNEL_NS_UTS);
    assert(!kernel_open_file_release(&file));
    struct kernel_fs_context fs={0},candidate={0};
    assert(!kernel_fs_context_create(&fs,mount,&heap));
    allocation_calls=0;allocation_fail_at=1;plain_allocation_fail=1;
    assert(!kernel_fs_context_prepare_unshare(&candidate,&fs,0,NULL)&&
        candidate.state==KERNEL_FS_CONTEXT_EMPTY&&!allocation_calls&&plain_allocation_fail);
    allocation_fail_at=plain_allocation_fail=0;
    struct kernel_fs_context shared={0};assert(!kernel_fs_context_acquire(&shared,&fs));
    plain_allocation_fail=1;
    assert(kernel_fs_context_prepare_unshare(&candidate,&fs,0,NULL)==-KERNEL_ENOMEM&&
        !plain_allocation_fail&&candidate.state==KERNEL_FS_CONTEXT_EMPTY&&kernel_fs_context_is_live(&shared));
    assert(!kernel_fs_context_prepare_unshare(&candidate,&fs,0,NULL)&&kernel_fs_context_is_live(&candidate));
    struct kernel_fs_context previous={0};
    kernel_fs_context_exchange(&fs,&candidate,&previous);
    assert(kernel_fs_context_is_live(&previous)&&candidate.state==KERNEL_FS_CONTEXT_MOVED);
    assert(!kernel_fs_context_release(&previous));
    candidate=(struct kernel_fs_context){0};
    assert(!kernel_fs_context_release(&shared));
    struct kernel_fs_mounts mounts=kernel_fs_context_mounts_snapshot(&fs);
    assert(kernel_mount_namespace_base(mounts.namespace)->id!=initial->id&&
        kernel_mount_namespace_base(mounts.namespace)->id!=id);
    assert(!kernel_fs_context_prepare_namespace(&candidate,&fs,mounts.namespace,0));
    kernel_fs_context_commit(&fs,&candidate);
    kernel_fs_mounts_release(&mounts);
    assert(!kernel_fs_context_release(&fs));
    kernel_heap_get_statistics(&heap,&current);
    assert(baseline.live_allocations==current.live_allocations);
    puts("PASS namespace-uts: isolated copy, OOM rollback, globally unique IDs, common FD lifetime and prepared FS commit");
}
static void namespace_shared_fs(struct kernel_vfs_mount *mount)
{
    struct kernel_fs_context fs={0},peer={0},target={0},candidate={0},old={0};
    assert(!kernel_fs_context_create(&fs,mount,&heap)&&!kernel_fs_context_acquire(&peer,&fs));
    assert(!kernel_fs_context_fork_mount_namespace(&target,&fs,NULL));
    uint64_t original=kernel_fs_context_namespace_id(&fs),selected=kernel_fs_context_namespace_id(&target);
    assert(original!=selected);
    struct kernel_fs_mounts target_mounts=kernel_fs_context_mounts_snapshot(&target);
    assert(kernel_fs_context_prepare_namespace(&candidate,&fs,target_mounts.namespace,0)==-KERNEL_EINVAL);
    assert(candidate.state==KERNEL_FS_CONTEXT_EMPTY);
    assert(!kernel_fs_context_prepare_namespace(&candidate,&fs,target_mounts.namespace,1));
    struct kernel_fs_context_record *shared_record=fs.record;
    struct kernel_fs_paths before=kernel_fs_context_snapshot(&fs),next=kernel_fs_context_snapshot(&candidate);
    assert(before.root!=next.root&&before.cwd!=next.cwd);
    uint32_t previous;assert(!kernel_fs_context_exchange_umask(&peer,0071,&previous));
    kernel_fs_context_exchange_paths_namespace(&fs,&candidate,&old);
    assert(fs.record==shared_record&&peer.record==shared_record&&candidate.state==KERNEL_FS_CONTEXT_MOVED);
    assert(kernel_fs_context_namespace_id(&fs)==selected&&kernel_fs_context_namespace_id(&peer)==original);
    struct kernel_fs_paths current=kernel_fs_context_snapshot(&fs),shared=kernel_fs_context_snapshot(&peer);
    struct kernel_fs_paths replaced=kernel_fs_context_snapshot(&old);
    assert(current.root==next.root&&current.cwd==next.cwd&&current.umask==0071);
    assert(shared.root==current.root&&shared.cwd==current.cwd&&shared.umask==0071);
    assert(replaced.root==before.root&&replaced.cwd==before.cwd&&kernel_fs_context_namespace_id(&old)==original);
    struct kernel_fs_context foreign={0};assert(!kernel_fs_context_fork_mount_namespace(&foreign,&peer,NULL));
    struct kernel_fs_paths foreign_paths=kernel_fs_context_snapshot(&foreign);
    assert(foreign_paths.root==shared.root&&foreign_paths.cwd==shared.cwd);
    assert(kernel_fs_context_namespace_id(&foreign)!=original&&kernel_fs_context_namespace_id(&foreign)!=selected);
    kernel_fs_paths_release(&foreign_paths);assert(!kernel_fs_context_release(&foreign));
    kernel_fs_paths_release(&before);kernel_fs_paths_release(&next);kernel_fs_paths_release(&current);
    kernel_fs_paths_release(&shared);kernel_fs_paths_release(&replaced);kernel_fs_mounts_release(&target_mounts);
    assert(!kernel_fs_context_release(&old)&&!kernel_fs_context_release(&target));
    assert(!kernel_fs_context_release(&fs)&&!kernel_fs_context_release(&peer)&&!kernel_vfs_reap_mounts());
    puts("PASS namespace-shared-fs: shared paths and umask, distinct mount owners, pure-MNT refusal, combined publication and foreign-path clone");
}
int main(int argc,char **argv)
{
    assert(argc==2);mm_test_attach(0);
    struct boot_memory_layout layout={0};layout.usable_count=1;
    layout.usable[0].base=(uintptr_t)pool;layout.usable[0].size=sizeof(pool);
    assert(!physical_page_allocator_init(&pages,&layout)&&!physical_page_allocator_bind_access(&pages,access)&&!physical_page_allocator_finalize(&pages));
    assert(!kernel_heap_init(&heap,&pages,address_of));
    assert(!riscv_sv39_page_table_init(&kernel,&pages));kernel.state=ARCH_MMU_STATE_ACTIVE;
    uint64_t baseline=physical_page_available(&pages);
    struct kernel_vfs_mount *mount=0;struct kernel_open_file_description *file=0;
    assert(!kernel_tmpfs_create(&heap,0,"nr_blocks=8",&mount));mount->noexec=mount->nodev=1;
    opened(mount,"/file",0755,&file);file->open_flags=2;
    if(!strcmp(argv[1],"namespace-uts"))namespace_uts(mount);
    else if(!strcmp(argv[1],"namespace-shared-fs"))namespace_shared_fs(mount);
    else if(!strcmp(argv[1],"created-tree"))created_tree_failures(mount);
    else if(!strcmp(argv[1],"pivot-owner"))mount_pivot_owner();
    else if(!strcmp(argv[1],"mount-api"))mount_tree_api(mount);
    else if(!strcmp(argv[1],"propagation"))mount_propagation(mount);
    else if(!strcmp(argv[1],"atime"))atime_policy(mount,&file->file);
    else if(!strcmp(argv[1],"executable-path"))mount_executable_path(mount);
    else if(!strcmp(argv[1],"move"))mount_move(mount);
    else if(!strcmp(argv[1],"cwd-unreachable"))mount_cwd_unreachable(mount);
    else if(!strcmp(argv[1],"views"))mount_views(mount);
    else if(!strcmp(argv[1],"view-tree"))mount_view_tree(mount);
    else if(!strcmp(argv[1],"view-cleanup"))mount_cleanup_failure(mount);
    else if(!strcmp(argv[1],"view-sync"))mount_detached_sync(mount);
    else if(!strcmp(argv[1],"view-sync-publish"))mount_sync_publication(mount);
    else if(!strcmp(argv[1],"view-deep"))mount_deep_views(mount);
    else if(!strcmp(argv[1],"view-chain"))mount_cleanup_chain(mount);
    else if(!strcmp(argv[1],"view-sync-owner"))mount_sync_owner(mount);
    else if(!strcmp(argv[1],"sync-rootless"))mount_sync_rootless();
    else if(!strcmp(argv[1],"sync-overlay"))mount_sync_overlay(mount);
    else if(!strcmp(argv[1],"rename-overlay"))mount_rename_overlay();
    else if(!strcmp(argv[1],"remount")){reconfiguration(mount,file);file=0;}
    else if(!strcmp(argv[1],"remount-race"))reconfiguration_race(mount,&file->file);
    else if(!strcmp(argv[1],"remount-sync"))reconfiguration_sync(mount);
    else if(!strcmp(argv[1],"execute"))execute(mount);
    else if(!strcmp(argv[1],"devices"))devices(mount);
    else if(!strcmp(argv[1],"mapping"))mapping(mount,&file);
    else {assert(!strcmp(argv[1],"admission")||!strcmp(argv[1],"locking"));admission(&file,!strcmp(argv[1],"locking"));}
    if(file)assert(!kernel_open_file_release(&file));
    assert(!kernel_vfs_unmount(mount));
    assert(!kernel_vfs_reap_mounts());
    struct kernel_heap_statistics stats;kernel_heap_get_statistics(&heap,&stats);
    assert(!stats.live_allocations&&!stats.current_pages&&physical_page_available(&pages)==baseline);
    assert(!physical_page_allocator_audit(&pages));printf("mount attributes: %s and final owners PASS\n",argv[1]);
}
