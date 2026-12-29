/* Exercise production procfs maps formatting and directory protocol. */
#include "../../fs/procfs.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static struct kernel_mm_proc_map fixture[6];
static struct kernel_vfs_file backing;
static unsigned references, allocations;
static int stat_error, allocation_fail;
static int fdinfo_pid = 42;
static int thread_exiting;
static struct kernel_heap heap;
static struct kernel_pid_registry view_a,view_b;
static struct procfs_mount proc={.pid_view=&view_a};
static struct kernel_vfs_instance instance={.backend_data=&proc};
static struct kernel_vfs_mount root_mount={.private_data=&instance};
static struct kernel_fs_context fs;
static struct kernel_pid retained_pid;
static unsigned pid_puts;
void kernel_task_identity_put(struct kernel_pid *id)
{assert(id==&retained_pid);pid_puts++;}

struct kernel_task *kernel_task_current(void) { return 0; }
/* The fixed process views use hidepid=0 and do not enumerate network controls. */
struct kernel_net_namespace *kernel_netns_current(void) { abort(); }
struct kernel_net_namespace *kernel_netns_initial(void) { abort(); }
unsigned kernel_netns_interface_find_key(const char *name, size_t length)
{ (void)name; (void)length; abort(); }
unsigned kernel_netns_interface_next_key(unsigned key, char name[16])
{ (void)key; (void)name; abort(); }
const struct kernel_credentials *kernel_credentials_current(void) { abort(); }
int kernel_credentials_in_group(const struct kernel_credentials *cred, uint32_t gid)
{ (void)cred; (void)gid; abort(); }
int kernel_proc_may_inspect(kernel_pid_t pid, uint64_t identity, int thread)
{ (void)pid; (void)identity; (void)thread; abort(); }
enum kernel_task_status kernel_task_fs_context_borrow(const struct kernel_task *t,
    const struct kernel_fs_context **out)
{ (void)t; *out = &fs; return KERNEL_TASK_STATUS_OK; }
struct kernel_fs_paths kernel_fs_context_snapshot(const struct kernel_fs_context *context)
{ assert(context == &fs); return (struct kernel_fs_paths){0}; }
void kernel_fs_paths_release(struct kernel_fs_paths *paths) { (void)paths; }
enum kernel_heap_status kernel_heap_allocate(struct kernel_heap *h, size_t size, void **out)
{
    assert(h == &heap);
    if (allocation_fail && --allocation_fail == 0) return KERNEL_HEAP_STATUS_EMPTY;
    *out = malloc(size); if (!*out) return KERNEL_HEAP_STATUS_EMPTY;
    allocations++; return KERNEL_HEAP_STATUS_OK;
}
void kernel_heap_release(struct kernel_heap *h, void *data)
{ assert(h == &heap && data && allocations); allocations--; free(data); }
int kernel_proc_maps_snapshot(kernel_pid_t pid, uint64_t identity,
    struct kernel_heap *h, struct kernel_mm_proc_map **rows, uint32_t *count,
    struct kernel_mm_proc_smap **details)
{
    assert(pid == 42 && identity == 17 && !*rows);
    size_t size=sizeof(fixture)+(details?6*sizeof(**details):0);
    if (kernel_heap_allocate(h, size, (void **)rows)) return -KERNEL_ENOMEM;
    memcpy(*rows, fixture, sizeof(fixture)); *count = 6; references++;
    if(details) {
        *details=(void *)(*rows+6);
        memset(*details,0,6*sizeof(**details));
        (*details)[0].maximum_permissions=KERNEL_MM_READ|KERNEL_MM_WRITE;
        (*details)[0].resident=4096;
        (*details)[0].pss=(*details)[0].pss_dirty=2048;
        (*details)[0].shared_dirty=4096;
        (*details)[1].swapped=4096;
    }
    return 0;
}
int kernel_proc_io_snapshot(kernel_pid_t pid, uint64_t identity,
    struct kernel_proc_io_counters *counts)
{
    int thread = (identity & KERNEL_PROC_THREAD_TARGET) != 0;
    assert(pid == (thread ? 43 : 42));
    assert((identity & ~KERNEL_PROC_THREAD_TARGET) == (thread ? 18U : 17U));
    *counts = (struct kernel_proc_io_counters){
        .rchar = thread ? 1U : 10U, .wchar = 80, .syscr = 2, .syscw = 1,
        .read_bytes = 512, .write_bytes = 4096, .cancelled_write_bytes = 4096,
    };
    return 0;
}
const struct kernel_vfs_file *kernel_open_file_vfs_borrow(const struct kernel_open_file_description *file)
{ assert((uintptr_t)file == 1 && references); return &backing; }
struct kernel_vfs_path *kernel_open_file_path(const struct kernel_open_file_description *file)
{ assert((uintptr_t)file == 1 && references); return (void *)(uintptr_t)2; }
enum kernel_open_file_status kernel_open_file_release(struct kernel_open_file_description **file)
{ assert((uintptr_t)*file == 1 && references); references--; *file = 0; return 0; }
int kernel_vfs_fstat(const struct kernel_vfs_file *file, struct kernel_vfs_stat *stat)
{
    assert(file == &backing && references);
    *stat = (struct kernel_vfs_stat){.dev = 0x123456789abcULL, .ino = 9876543210ULL};
    return stat_error;
}
int kernel_vfs_path_link_string(const struct kernel_vfs_path *path,
    const struct kernel_vfs_path *root, char *text, size_t size)
{
    (void)root; assert((uintptr_t)path == 2 && size > 64 && references);
    strcpy(text, "/actual\nfile (deleted)"); return 0;
}
uint64_t kernel_vfs_file_inode(const struct kernel_vfs_file *file)
{ return ((struct kernel_vfs_node *)file->private_data)->inode; }
int kernel_proc_process_identity(kernel_pid_t pid, uint64_t *identity)
{ assert(pid == 42); *identity = 17; return 0; }
int kernel_proc_thread_identity(kernel_pid_t group, uint64_t identity, kernel_pid_t tid, uint64_t *out)
{ assert(!group && !identity && tid == 43); *out = 18; return 0; }
int kernel_proc_thread_resources_live(kernel_pid_t tid, uint64_t identity)
{ assert(tid == 43 && identity == 18); return thread_exiting ? -KERNEL_ENOENT : 0; }
int kernel_proc_thread_group(kernel_pid_t tid, uint64_t identity, kernel_pid_t *tgid, uint64_t *out)
{ (void)tid; (void)identity; (void)tgid; (void)out; abort(); }
int kernel_proc_next_thread(kernel_pid_t tgid, uint64_t identity, kernel_pid_t after,
    kernel_pid_t *tid, uint64_t *out)
{ (void)tgid; (void)identity; (void)after; (void)tid; (void)out; abort(); }
int kernel_proc_next_fd(kernel_pid_t pid, uint64_t identity, int after, int *fd)
{ assert(pid == 43 && identity == (18 | KERNEL_PROC_THREAD_TARGET));
  if (after < 1023) { *fd = 1023; return 0; } return -KERNEL_ENOENT; }
int kernel_proc_next_process(kernel_pid_t after, kernel_pid_t *pid, uint64_t *identity)
{ (void)after; (void)pid; (void)identity; abort(); }
int kernel_proc_fdinfo_snapshot_in(struct kernel_pid_registry *view,kernel_pid_t pid,uint64_t identity,int fd,
    struct kernel_proc_fdinfo *info)
{
    (void)view;
    assert(pid==42 && identity==17 && fd==9);
    *info=(struct kernel_proc_fdinfo){.position=99,.flags=02000002,.mount_id=12,
        .inode=7,.pidfd=1,.pid=fdinfo_pid};
    return 0;
}
int kernel_inotify_fdinfo(const struct kernel_open_file_description *file, struct kernel_heap *heap,
    char **buffer, size_t *length)
{
    (void)file; (void)heap; (void)buffer; (void)length; abort();
}
int kernel_fanotify_fdinfo(const struct kernel_open_file_description *file, struct kernel_heap *heap,
    char **buffer, size_t *length)
{ (void)file; (void)heap; (void)buffer; (void)length; abort(); }
/* Directory adapter fixture: query semantics are exercised separately against
 * production scheduler identities by proc_index.c. */
int kernel_proc_view_lookup(struct kernel_pid_registry *view, kernel_pid_t number,
    kernel_pid_t group, uint64_t generation, int thread, kernel_pid_t *canonical, uint64_t *out)
{
    assert(view==&view_a || view==&view_b);
    if(thread) {
        assert(view==&view_a && group==42 && generation==17);
        if(number!=3)return -KERNEL_ENOENT;
        *canonical=43;*out=18;return 0;
    }
    assert(!group && !generation);
    if(number!=1)return -KERNEL_ENOENT;
    *canonical=view==&view_a?42:43;*out=view==&view_a?17:18;return 0;
}
int kernel_proc_view_next(struct kernel_pid_registry *view, kernel_pid_t after,
    kernel_pid_t group, uint64_t generation, int thread, kernel_pid_t *number,
    kernel_pid_t *canonical, uint64_t *out)
{
    *number=thread?3:1;
    return after>=*number?-KERNEL_ENOENT:
        kernel_proc_view_lookup(view,*number,group,generation,thread,canonical,out);
}
static void directory_views(void)
{
    struct procfs_mount other={.pid_view=&view_b};
    struct kernel_vfs_instance second={.backend_data=&other};
    uint64_t first,second_inode,next,ino;uint32_t mode;uint8_t type;char name[24];
    assert(!proc_lookup(&instance,PROC_ROOT_INODE,"1",1,&first,&mode));
    assert(!proc_lookup(&second,PROC_ROOT_INODE,"1",1,&second_inode,&mode));
    assert(proc_inode_pid(first)==42 && proc_inode_identity(first)==17);
    assert(proc_inode_pid(second_inode)==43 && first!=second_inode);
    assert(proc_lookup(&instance,PROC_ROOT_INODE,"42",2,&ino,&mode)==-KERNEL_ENOENT);
    struct kernel_vfs_node root={.inode=PROC_ROOT_INODE,.instance=&instance};
    struct kernel_vfs_file file={.mount=&root_mount,.private_data=&root};
    uint64_t flags_inode;
    assert(!proc_lookup(&instance,PROC_ROOT_INODE,"kpageflags",10,&flags_inode,&mode));
    assert(flags_inode==PROC_KPAGEFLAGS_INODE && mode==(KERNEL_VFS_S_IFREG | 0400));
    for(next=2;next<PROC_ROOT_STATIC_COUNT;) {
        uint64_t position=next;
        assert(proc_dir_entry(&file,position,&next,&ino,&type,name,sizeof(name))==1 && next>position);
        if(ino==flags_inode)break;
    }
    assert(!strcmp(name,"kpageflags") && ino==flags_inode && type==8);
    assert(proc_dir_entry(&file,PROC_ROOT_STATIC_COUNT,&next,&ino,&type,name,sizeof(name))==1);
    assert(!strcmp(name,"1") && next==PROC_ROOT_STATIC_COUNT+1 && ino==first);
    assert(!proc_dir_entry(&file,next,&next,&ino,&type,name,sizeof(name)));
    root.inode=proc_pid_inode(42,17,PROC_TASK_DIR_KIND);
    assert(!proc_lookup(&instance,root.inode,"3",1,&first,&mode));
    assert(proc_inode_pid(first)==43 && proc_inode_identity(first)==18);
    assert(proc_dir_entry(&file,2,&next,&ino,&type,name,sizeof(name))==1);
    assert(!strcmp(name,"3") && next==5 && ino==first);
    assert(!proc_dir_entry(&file,next,&next,&ino,&type,name,sizeof(name)));
    puts("PASS procfs fixed-view directory adapter: local names/cookies, canonical inode generations and thread lookup");
}

enum kernel_open_file_kind kernel_open_file_kind(const struct kernel_open_file_description *file)
{(void)file; return KERNEL_OPEN_FILE_KIND_REGULAR;}
int kernel_open_file_pseudo_stat(const struct kernel_open_file_description *file,struct kernel_vfs_stat *stat)
{(void)file;(void)stat;abort();}
const char *kernel_bpf_fd_name(const struct kernel_open_file_description *file)
{(void)file;abort();}
int main(void)
{
    directory_views();
    for (unsigned i = 0; i < 6; i++) fixture[i] = (struct kernel_mm_proc_map){
        .start = 0x100000ULL + i * 0x10000ULL, .end = 0x101000ULL + i * 0x10000ULL,
        .permissions = KERNEL_MM_READ | KERNEL_MM_WRITE };
    fixture[0].role = KERNEL_VMA_ROLE_HEAP;
    fixture[1].role = KERNEL_VMA_ROLE_STACK;
    fixture[2].role = KERNEL_VMA_ROLE_VDSO;
    fixture[2].permissions = KERNEL_MM_READ | KERNEL_MM_EXECUTE;
    fixture[3].permissions = 0;
    fixture[4].shared = 1;
    fixture[5].file = (void *)(uintptr_t)1; fixture[5].offset = 0x12345000;
    struct kernel_vfs_node node = {.instance=&instance,.inode = proc_pid_inode(42, 17, PROC_PID_MAPS_KIND)};
    assert(!proc_inode_is_thread(node.inode));
    uint64_t identity; assert(!proc_inode_identity_current(node.inode, &identity) && identity == 17);
    uint64_t directory = proc_pid_inode(42, 17, PROC_PID_DIR_KIND), inode, next;
    uint32_t mode; assert(!proc_lookup(&instance, directory, "maps", 4, &inode, &mode));
    assert(inode == node.inode && mode == (KERNEL_VFS_S_IFREG | 0444));
    struct kernel_vfs_node dir_node = {.inode = directory};
    struct kernel_vfs_file dir = {.private_data = &dir_node};
    char name[32]; uint8_t type;
    assert(proc_dir_entry(&dir, 10, &next, &inode, &type, name, sizeof(name)) == 1);
    assert(!strcmp(name, "maps") && next == 11 && inode == node.inode && type == 8);
    assert(proc_dir_entry(&dir, next, &next, &inode, &type, name, sizeof(name))==1);
    assert(!strcmp(name,"fdinfo") && type==4);
    const char *tail_names[]={"ns","mountinfo","comm","cgroup","coredump_filter","io","pagemap"};
    for(unsigned i=0;i<sizeof(tail_names)/sizeof(tail_names[0]);i++) {
        assert(proc_dir_entry(&dir,next,&next,&inode,&type,name,sizeof(name))==1);
        assert(!strcmp(name,tail_names[i]));
    }
    const uint64_t after_pagemap=next;
    uint64_t thread_dir = proc_pid_inode(43, 18, PROC_TID_DIR_KIND);
    const char *thread_names[] = {"stat", "status", "exe", "cwd", "root", "maps", "fd", "fdinfo"};
    struct kernel_vfs_node tnode = {.inode = thread_dir};
    struct kernel_vfs_file tdir = {.private_data = &tnode};
    for (unsigned i = 0; i < 8; i++) {
        uint64_t found; uint32_t found_mode;
        assert(!proc_lookup(&instance, thread_dir, thread_names[i], strlen(thread_names[i]), &found, &found_mode));
        assert(proc_inode_is_thread(found) && proc_inode_pid(found) == 43 && proc_inode_identity(found) == 18);
        assert(proc_dir_entry(&tdir, i + 2, &next, &inode, &type, name, sizeof(name)) == 1);
        assert(!strcmp(name, thread_names[i]) && inode == found && next == i + 3);
    }
    for (unsigned thread = 0; thread < 2; thread++) {
        struct kernel_vfs_file *parent = thread ? &tdir : &dir;
        uint64_t found;
        assert(!proc_lookup(&instance, thread ? thread_dir : directory, "io", 2, &found, &mode));
        assert(mode == (KERNEL_VFS_S_IFREG | 0400U));
        assert(proc_dir_entry(parent, thread ? 15U : 17U, &next, &inode, &type, name, sizeof(name)) == 1);
        assert(!strcmp(name, "io") && inode == found && type == 8U);
        uint64_t pagemap;
        assert(!proc_lookup(&instance, thread ? thread_dir : directory, "pagemap", 7, &pagemap, &mode));
        assert(mode == (KERNEL_VFS_S_IFREG | 0400U));
        assert(proc_inode_is_thread(pagemap) == (int)thread);
        assert(proc_dir_entry(parent, next, &next, &inode, &type, name, sizeof(name)) == 1);
        assert(!strcmp(name,"pagemap") && inode == pagemap && type == 8U);
        if (!thread) {
            assert(next==after_pagemap);
            const char *process_only[]={"timerslack_ns","uid_map","gid_map","setgroups"};
            for (unsigned i=0;i<sizeof(process_only)/sizeof(process_only[0]);i++) {
                uint64_t entry;
                assert(!proc_lookup(&instance,directory,process_only[i],strlen(process_only[i]),&entry,&mode));
                assert(proc_dir_entry(parent,next,&next,&inode,&type,name,sizeof(name))==1);
                assert(!strcmp(name,process_only[i]) && inode==entry && type==8U);
            }
        }
        const char *common_tail[]={"oom_score_adj","smaps"};
        for(unsigned i=0;i<2;i++) {
            uint64_t entry;
            assert(!proc_lookup(&instance,thread?thread_dir:directory,common_tail[i],
                strlen(common_tail[i]),&entry,&mode));
            assert(proc_dir_entry(parent,next,&next,&inode,&type,name,sizeof(name))==1);
            assert(!strcmp(name,common_tail[i]) && inode==entry && type==8U);
            assert(proc_inode_is_thread(inode)==(int)thread);
        }
        assert(!proc_dir_entry(parent, next, &next, &inode, &type, name, sizeof(name)));
        struct kernel_vfs_node io_node = {.inode=found};
        char *counters = NULL;
        size_t size;
        assert(!proc_io_snapshot(&io_node, &heap, &counters, &size));
        const char *expected = thread ?
            "rchar: 1\nwchar: 80\nsyscr: 2\nsyscw: 1\nread_bytes: 512\nwrite_bytes: 4096\ncancelled_write_bytes: 4096\n" :
            "rchar: 10\nwchar: 80\nsyscr: 2\nsyscw: 1\nread_bytes: 512\nwrite_bytes: 4096\ncancelled_write_bytes: 4096\n";
        assert(strlen(expected) == size && !memcmp(counters, expected, size));
        kernel_heap_release(&heap, counters);
    }
    /* TID identity can remain visible after resources begin exiting. */
    thread_exiting = 1;
    for (unsigned i = 2; i < 8; i++)
        assert(proc_lookup(&instance, thread_dir, thread_names[i], strlen(thread_names[i]), &inode, &mode) == -KERNEL_ENOENT);
    assert(!proc_lookup(&instance, thread_dir, "stat", 4, &inode, &mode));
    thread_exiting = 0;
    for (unsigned kind = PROC_PID_FD_DIR_KIND; kind <= PROC_PID_FDINFO_DIR_KIND; kind += 7) {
        uint64_t fd_dir = proc_thread_resource_inode(43, 18, kind, 0);
        struct kernel_vfs_node fdnode = {.inode = fd_dir};
        struct kernel_vfs_file fddir = {.private_data = &fdnode};
        assert(!proc_lookup(&instance, fd_dir, "1023", 4, &inode, &mode));
        assert(proc_inode_is_thread(inode) && proc_inode_fd(inode) == 1023);
        assert(proc_inode_kind(inode) == (kind == PROC_PID_FD_DIR_KIND ? PROC_PID_FD_LINK_KIND : PROC_PID_FDINFO_KIND));
        assert(proc_dir_entry(&fddir, 2, &next, &inode, &type, name, sizeof(name)) == 1);
        assert(!strcmp(name, "1023") && proc_inode_fd(inode) == 1023);
        assert(proc_dir_entry(&fddir, 1, &next, &inode, &type, name, sizeof(name)) == 1);
        assert(inode == thread_dir);
    }
    char *text = 0; size_t length = 0;
    assert(!proc_maps_snapshot(&node, &heap, &text, &length));
    assert(strlen(text) == length && !references && allocations == 1);
    const char *names[] = {"[heap]", "[stack]", "[vdso]", "", "", "/actual\\012file (deleted)"};
    char *line = text;
    for (unsigned i = 0; i < 6; i++) {
        unsigned long long start, end, offset, ino; unsigned major, minor; char perms[5]; int consumed = 0;
        assert(sscanf(line, "%llx-%llx %4s %llx %x:%x %llu %n", &start, &end,
            perms, &offset, &major, &minor, &ino, &consumed) == 7);
        assert(start == fixture[i].start && end == fixture[i].end && offset == fixture[i].offset);
        assert(perms[3] == (fixture[i].shared ? 's' : 'p'));
        assert(!strncmp(perms, i == 2 ? "r-x" : i == 3 ? "---" : "rw-", 3));
        if (i == 5) assert(major == 0x189a && minor == 0x234567bc && ino == 9876543210ULL);
        else assert(!major && !minor && !ino);
        char *end_line = strchr(line, '\n'); assert(end_line);
        if (*names[i]) assert((size_t)(end_line - line - consumed) == strlen(names[i]) && !strncmp(line + consumed, names[i], strlen(names[i])));
        line = end_line + 1;
    }
    assert(!*line); kernel_heap_release(&heap, text);
    assert(!proc_lookup(&instance,directory,"smaps",5,&inode,&mode));
    assert(proc_inode_kind(inode)==PROC_PID_SMAPS_KIND && !proc_inode_is_thread(inode));
    struct kernel_vfs_node smaps={.inode=inode};
    text=NULL;
    assert(!proc_maps_snapshot(&smaps,&heap,&text,&length));
    assert(strlen(text)==length && !references && allocations==1);
    assert(strstr(text,"Size:           4 kB\n") && strstr(text,"Rss:            4 kB\n"));
    assert(strstr(text,"Pss:            2 kB\nPss_Dirty:      2 kB\n"
        "Shared_Clean:   0 kB\nShared_Dirty:   4 kB\n"
        "Private_Clean:  0 kB\nPrivate_Dirty:  0 kB\n"));
    assert(strstr(text,"Swap:           4 kB\n") && strstr(text,"VmFlags: rd wr mr mw \n"));
    kernel_heap_release(&heap,text);
    for (int failed = 1; failed <= 3; failed++) {
        allocation_fail = failed; text = 0;
        assert(proc_maps_snapshot(&node, &heap, &text, &length) == -KERNEL_ENOMEM);
        assert(!text && !references && !allocations);
    }
    allocation_fail = 0; stat_error = -KERNEL_EIO; text = 0;
    assert(proc_maps_snapshot(&node, &heap, &text, &length) == -KERNEL_EIO);
    assert(!text && !references && !allocations);
    stat_error=0;allocation_fail=0;
    node.inode=proc_pid_inode_fd(42,17,PROC_PID_FDINFO_KIND,9);
    text=0;assert(!proc_fdinfo_snapshot(&node,&heap,&text,&length));
    assert(strstr(text,"pos:\t99\n") && strstr(text,"flags:\t02000002\n") &&
        strstr(text,"Pid:\t42\nNSpid:\t42\n"));kernel_heap_release(&heap,text);
    fdinfo_pid=-1;text=0;assert(!proc_fdinfo_snapshot(&node,&heap,&text,&length));
    assert(strstr(text,"Pid:\t-1\nNSpid:\t-1\n"));kernel_heap_release(&heap,text);
    allocation_fail=1;text=0;assert(proc_fdinfo_snapshot(&node,&heap,&text,&length)==-KERNEL_ENOMEM);
    assert(!text && !allocations);
    proc.backend.root=proc_root;
    struct kernel_vfs_instance proc_instance={.ops=&proc.backend};
    struct kernel_vfs_mount proc_mount={.private_data=&proc_instance};
    struct kernel_vfs_node pid_node={.inode=proc_pid_inode(42,17,PROC_PID_DIR_KIND),.backend_data=&retained_pid};
    struct kernel_vfs_file pid_directory={.mount=&proc_mount,.private_data=&pid_node};
    assert(kernel_procfs_process_identity(&pid_directory)==&retained_pid);
    pid_node.inode=proc_pid_inode(42,17,PROC_TID_DIR_KIND);
    assert(!kernel_procfs_process_identity(&pid_directory));
    pid_node.inode=PROC_ROOT_INODE;assert(!kernel_procfs_process_identity(&pid_directory));
    pid_node.inode=proc_pid_inode(42,17,PROC_PID_DIR_KIND);
    assert(!proc_close_node(&pid_node) && !pid_node.backend_data && pid_puts==1);
    puts("PASS proc pidfd fdinfo emits both Pid/NSpid, retained-dead -1, flags and allocation ownership");
    puts("PASS proc maps directory/type, Linux fields, real backing identity/path, labels, permissions, escaping and failure owner release");
    return 0;
}
