/* Production proc queries and PID identities; scheduler fixtures own storage. */
#include "../../kernel/sched/proc.c"
#include "../../kernel/namespace.c"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

struct kernel_scheduler scheduler;
struct kernel_raw_lock kernel_wait_domain;
_Thread_local uintptr_t sync_test_irq;
static struct kernel_cpu cpus[2];
static _Thread_local struct kernel_cpu *active;
static struct kernel_task tasks[6];
static struct kernel_resource_limits limits[6];
static struct kernel_pid ids[7];
static struct kernel_namespace namespaces[6][3];
static struct kernel_namespace initial_net={
    .references=1,.type=KERNEL_NS_NET,.id=KERNEL_NS_INITIAL_NET_ID
};
struct kernel_net_namespace *kernel_netns_initial(void)
{ return (struct kernel_net_namespace *)&initial_net; }
static struct kernel_namespace initial_cgroup={.references=1,.type=KERNEL_NS_CGROUP,.id=4026531835};
struct kernel_namespace *kernel_cgroup_namespace_initial(void)
{ return &initial_cgroup; }
static unsigned namespace_change;
static struct kernel_credentials namespace_credentials;
static uint64_t bitmap[2];
static unsigned all_steps, ancestry_steps;
static int invalidate_ancestry, reset_actions, replace_mm;
static struct kernel_task *snapshot_group_change;
static unsigned maps_mm_refs, maps_file_refs, maps_calls;
static pthread_barrier_t action_barrier;
static struct kernel_signal_table actions;
void *sync_test_cpu(void) { return active; }
void *sync_test_current_task(void) { return active->current; }
struct kernel_task *kernel_task_current(void) { return active->current; }
uint32_t kernel_ptrace_tracer_tid_locked(const struct kernel_task *task)
{
    assert(active->raw_locks && active->raw_locks->lock==&kernel_wait_domain && !task->ptrace);
    return 0;
}
void scheduler_task_get_locked(struct kernel_task *task)
{ assert(active->raw_locks && task->accounted); task->storage_borrows++; }
struct kernel_task *scheduler_task_lookup(kernel_pid_t tid,enum kernel_pid_role role,uint64_t generation)
{
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    struct kernel_task *task=process_find_identity(tid,role);
    struct kernel_pid *id=process_identity(task,role);
    if(!task || !id || (generation&&id->generation!=generation) ||
       !task->accounted || task->retirement)return 0;
    scheduler_task_get_locked(task);return task;
}
struct kernel_task *kernel_task_find_user_tid(struct kernel_task *caller,kernel_pid_t tid)
{
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    struct kernel_task *task=process_find_identity_in(tid,KERNEL_PID_TID,process_pid_active(caller));
    if(!task || !task->accounted || task->retirement)return NULL;
    scheduler_task_get_locked(task);return task;
}

void scheduler_task_put(struct kernel_task *task)
{
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    assert(task->storage_borrows); task->storage_borrows--;
}
void scheduler_task_cursor_begin(struct scheduler_task_cursor *cursor)
{
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    cursor->task = scheduler.all_tasks;
    if (cursor->task) scheduler_task_get_locked(cursor->task);
}
void scheduler_task_cursor_next(struct scheduler_task_cursor *cursor)
{
    struct kernel_task *old = cursor->task;
    all_steps++;
    { KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
      cursor->task = old->all_next;
      if (cursor->task) scheduler_task_get_locked(cursor->task); }
    scheduler_task_put(old);
}
void scheduler_task_cursor_end(struct scheduler_task_cursor *cursor)
{ if (cursor->task) scheduler_task_put(cursor->task); cursor->task = 0; }
void scheduler_group_cursor_begin(struct kernel_task *task, struct scheduler_group_cursor *cursor)
{
    *cursor = (struct scheduler_group_cursor){0};
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    cursor->leader = cursor->task = task->group_leader;
    scheduler_task_get_locked(cursor->leader);
}
void scheduler_group_cursor_next(struct scheduler_group_cursor *cursor)
{
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    cursor->task = cursor->task->group_next;
    if (cursor->task == cursor->leader) cursor->task = 0;
}
void scheduler_group_cursor_end(struct scheduler_group_cursor *cursor)
{ scheduler_task_put(cursor->leader); *cursor = (struct scheduler_group_cursor){0}; }
int scheduler_task_descends_from(struct kernel_task *task, const struct kernel_task *root, uint64_t identity)
{
    (void)identity;
    assert(!active->raw_locks && task->storage_borrows && root->storage_borrows);
    ancestry_steps++;
    int result = 0;
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    for (struct kernel_task *at = task; at; at = at->group_leader->parent)
        if (at == root) { result = 1; break; }
    if (invalidate_ancestry && task == &tasks[1]) {
        invalidate_ancestry = 0;
        kernel_pid_detach(&task->identities[KERNEL_PID_TGID]);
    }
    return result;
}
uint64_t kernel_signal_pending_count_locked(const struct kernel_task *t) { (void)t;assert(active->raw_locks); return 0; }
struct kernel_tty *kernel_task_controlling_tty(const struct kernel_task *task)
{
    if (snapshot_group_change) {
        assert(!active->raw_locks && task->storage_borrows);
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        snapshot_group_change->group_leader=snapshot_group_change;
        snapshot_group_change=NULL;
    }
    if (replace_mm) {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        tasks[1].mm.record = (void *)(uintptr_t)2; replace_mm = 0;
    }
    if (reset_actions) {
        reset_actions = 0;
        /* The remote reset commits after the metadata capture, before formatting. */
        pthread_barrier_wait(&action_barrier);
        pthread_barrier_wait(&action_barrier);
    }
    return 0;
}
uint64_t kernel_tty_rdev(const struct kernel_tty *tty) { (void)tty; return 0; }
int32_t kernel_tty_foreground_in(const struct kernel_tty *tty,const struct kernel_pid_registry *view) { (void)tty; (void)view; return -1; }
void scheduler_usage_snapshot(const struct kernel_task *task, int thread, struct kernel_task_usage *usage)
{ (void)task; (void)thread; *usage = (struct kernel_task_usage){0}; }
enum kernel_mm_status kernel_mm_proc_memory_snapshot(const struct kernel_mm *mm, struct kernel_mm_proc_memory *result)
{
    assert(!active->raw_locks && maps_mm_refs && mm->record == (void *)(uintptr_t)1);
    *result = (struct kernel_mm_proc_memory){.virtual_bytes = 123456, .resident_pages = 7};
    return 0;
}

enum kernel_heap_status kernel_heap_allocate(struct kernel_heap *h,size_t s,void **out)
{(void)h;*out=malloc(s);return *out?0:KERNEL_HEAP_STATUS_EMPTY;}
enum kernel_heap_status kernel_heap_allocate_zeroed(struct kernel_heap *h,size_t n,size_t s,void **out)
{(void)h;*out=calloc(n,s);return *out?0:KERNEL_HEAP_STATUS_EMPTY;}
void kernel_heap_release(struct kernel_heap *h,void *p){(void)h;free(p);}
static void setup(void)
{
    for(unsigned i=0;i<6;i++)kernel_exec_security_put(tasks[i].exec_security);
    scheduler = (struct kernel_scheduler){0};
    memset(tasks, 0, sizeof(tasks)); memset(ids, 0, sizeof(ids));
    assert(kernel_pid_allocator_init(&scheduler.pid_allocator, bitmap, 128) == KERNEL_PID_STATUS_OK);
    assert(!kernel_pid_registry_init(&scheduler.identities,&scheduler.pid_allocator,NULL));
    for (unsigned i = 0; i < 6; i++) {
        struct kernel_task *task = &tasks[i];
        kernel_raw_lock_init(&task->files_access,KERNEL_RAW_RANK_TASK_FILES);
        const uint32_t types[]={KERNEL_NS_MNT,KERNEL_NS_UTS,KERNEL_NS_IPC};
        for(unsigned j=0;j<3;j++)namespaces[i][j]=(struct kernel_namespace){.references=1,.type=types[j],.id=1000+i*3+j};
        task->uts_namespace=&namespaces[i][1];task->ipc_namespace=&namespaces[i][2];
        task->limits=&limits[i];
        limits[i].values[KERNEL_RLIMIT_RSS].current=UINT64_MAX;
        task->exec_security=kernel_exec_security_create(&scheduler.identity_heap,1);
        assert(task->exec_security);
        assert(kernel_pid_publish(&scheduler.identities, &ids[i]) == KERNEL_PID_STATUS_OK);
        task->arch.user_mode = task->accounted = task->tid_owned = 1;
        task->tid = ids[i].number; task->state = KERNEL_THREAD_STATE_READY;
        task->group_leader = task->group_next = task->group_previous = task;
        task->group_members = 1; task->parent = i ? &tasks[0] : 0;
        task->all_next = i < 5 ? &tasks[i + 1] : 0;
        kernel_pid_attach(&task->identities[KERNEL_PID_TID], &ids[i], KERNEL_PID_TID, task);
        kernel_pid_attach(&task->identities[KERNEL_PID_TGID], &ids[i], KERNEL_PID_TGID, task);
    }
    scheduler.identities.child_reaper=&ids[0];
    /* Task 3 is a member of task 2; task 4 is outside init's ancestry. */
    kernel_pid_detach(&tasks[2].identities[KERNEL_PID_TGID]);
    tasks[2].limits=tasks[1].limits;
    tasks[2].group_leader = &tasks[1]; tasks[2].parent = 0;
    tasks[1].group_next = tasks[1].group_previous = &tasks[2];
    tasks[2].group_next = tasks[2].group_previous = &tasks[1];
    tasks[1].group_members = 2;
    tasks[3].parent = 0;
    /* An identity can remain published for a process-group/session owner. */
    kernel_pid_detach(&tasks[4].identities[KERNEL_PID_TID]);
    kernel_pid_detach(&tasks[4].identities[KERNEL_PID_TGID]);
    assert(kernel_pid_reserve(&scheduler.identities, &ids[6]) == KERNEL_PID_STATUS_OK);
    scheduler.init_task = scheduler.all_tasks = &tasks[0];
    all_steps = ancestry_steps = 0;
}
static void borrows_returned(void)
{ for (unsigned i = 0; i < 6; i++) assert(!tasks[i].storage_borrows); }
/* Each thread can own a distinct fs/files wrapper. Proc must borrow the
 * selected TID rather than silently redirecting to its group leader. */
struct kernel_fs_paths kernel_fs_context_snapshot(const struct kernel_fs_context *fs)
{
    assert(fs == &tasks[1].fs || fs == &tasks[2].fs);
    return (struct kernel_fs_paths){.root = (void *)(uintptr_t)1,
        .cwd = (void *)(uintptr_t)(fs == &tasks[1].fs ? 2 : 3)};
}
void kernel_fs_paths_release(struct kernel_fs_paths *paths) { (void)paths; }
struct kernel_fs_mounts kernel_fs_context_mounts_snapshot(const struct kernel_fs_context *fs)
{
    unsigned task=fs==&tasks[1].fs ? 1 : 2;
    assert(fs==&tasks[task].fs && kernel_raw_lock_owned(&tasks[task].files_access));
    struct kernel_namespace *ns=kernel_namespace_get(&namespaces[task][0]);
    if(namespace_change) {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        if(namespace_change==1)tasks[1].mm.record=(void *)(uintptr_t)2;
        if(namespace_change==2)tasks[1].credentials=&namespace_credentials;
        if(namespace_change==3)ids[1].generation++;
        if(namespace_change==4)tasks[1].proc_exiting=1;
    }
    return (struct kernel_fs_mounts){.namespace=(struct kernel_mount_namespace *)ns};
}
struct kernel_namespace *kernel_mount_namespace_base(struct kernel_mount_namespace *ns)
{return (struct kernel_namespace *)ns;}
void kernel_fs_mounts_release(struct kernel_fs_mounts *mounts)
{
    assert(!active->raw_locks);
    kernel_namespace_put((struct kernel_namespace *)mounts->namespace);
    *mounts=(struct kernel_fs_mounts){0};
}
int kernel_vfs_path_acquire(struct kernel_vfs_path *path)
{ assert((uintptr_t)path >= 1 && (uintptr_t)path <= 3); return 0; }
int kernel_vfs_path_release(struct kernel_vfs_path **path) { *path = 0; return 0; }
enum kernel_mm_status kernel_mm_executable_path_acquire(const struct kernel_mm *mm,
    struct kernel_vfs_path **path) { (void)mm; (void)path; return KERNEL_MM_STATUS_INVALID_ARGUMENT; }
int kernel_files_is_live(const struct kernel_files *files)
{ return files == &tasks[1].files || files == &tasks[2].files; }
int kernel_files_next_open_fd(const struct kernel_files *files, int after, int *fd)
{ int n = files == &tasks[1].files ? 41 : 42; if (after >= n) return -KERNEL_ENOENT; *fd = n; return 0; }
static void thread_resources_case(void)
{
    setup(); active->current = &tasks[1];
    uint64_t leader = ids[1].generation, thread = ids[2].generation | KERNEL_PROC_THREAD_TARGET;
    struct kernel_vfs_path *path = 0;
    assert(!kernel_proc_process_path_acquire(2, leader, KERNEL_PROC_PATH_CWD, 0, &path));
    assert((uintptr_t)path == 2); assert(!kernel_vfs_path_release(&path));
    assert(!kernel_proc_process_path_acquire(3, thread, KERNEL_PROC_PATH_CWD, 0, &path));
    assert((uintptr_t)path == 3); assert(!kernel_vfs_path_release(&path));
    int fd; assert(!kernel_proc_next_fd(2, leader, -1, &fd) && fd == 41);
    assert(!kernel_proc_next_fd(3, thread, -1, &fd) && fd == 42);
    assert(kernel_proc_next_fd(3, thread + 1, -1, &fd) == -KERNEL_ENOENT);
    assert(!kernel_proc_thread_resources_live(3, ids[2].generation));
    tasks[2].proc_exiting = 1;
    uint64_t still_visible;
    assert(!kernel_proc_thread_identity(2, ids[1].generation, 3, &still_visible));
    assert(kernel_proc_thread_resources_live(3, ids[2].generation) == -KERNEL_ENOENT);
    assert(kernel_proc_next_fd(3, thread, -1, &fd) == -KERNEL_ENOENT);
    tasks[2].proc_exiting = 0; borrows_returned(); active->current = 0;
    puts("PASS proc selected TID owns files and cwd; stale and exiting identities rejected");
}
static void namespace_handles_case(void)
{
    const uint32_t mask=KERNEL_NS_ALL;
    for(namespace_change=0;namespace_change<=4;namespace_change++) {
        setup();active->current=&tasks[1];
        struct kernel_namespace *owners[KERNEL_NS_SLOT_COUNT]={0};
        namespace_credentials=*kernel_credentials_initial();
        int error=kernel_proc_namespaces_handle(2,ids[1].generation,mask,1,owners);
        if(namespace_change) {
            assert(error==(namespace_change>=3 ? -KERNEL_ENOENT : -KERNEL_EACCES));
            for(unsigned i=0;i<KERNEL_NS_SLOT_COUNT;i++)assert(!owners[i]);
        } else {
            assert(!error);
            for(unsigned i=0;i<3;i++) {
                assert(owners[i]==&namespaces[1][i] && owners[i]->references==2);
                kernel_namespace_put(owners[i]);
            }
            assert(process_pid_namespace_registry(owners[3])==&scheduler.identities);
            assert(owners[3]->id==KERNEL_NS_INITIAL_PID_ID);
            kernel_namespace_put(owners[3]);
            assert(owners[KERNEL_NS_SLOT_NET]==&initial_net && initial_net.references==2);
            kernel_namespace_put(owners[KERNEL_NS_SLOT_NET]);
            assert(owners[KERNEL_NS_SLOT_USER]==kernel_userns_initial());
            kernel_namespace_put(owners[KERNEL_NS_SLOT_USER]);
            assert(owners[KERNEL_NS_SLOT_CGROUP]==&initial_cgroup && initial_cgroup.references==2);
            kernel_namespace_put(owners[KERNEL_NS_SLOT_CGROUP]);
            struct kernel_namespace *thread=0;
            assert(!kernel_proc_namespace_handle(3,ids[2].generation|KERNEL_PROC_THREAD_TARGET,KERNEL_NS_UTS,&thread));
            assert(thread==&namespaces[2][1]);kernel_namespace_put(thread);
            thread=0;
            assert(kernel_proc_namespace_handle(3,(ids[2].generation+1)|KERNEL_PROC_THREAD_TARGET,KERNEL_NS_IPC,&thread)==-KERNEL_ENOENT);
            struct kernel_namespace thread_net={.references=1,.type=KERNEL_NS_NET,.id=5000};
            tasks[2].net_namespace=(struct kernel_net_namespace *)&thread_net;
            assert(!kernel_proc_namespace_handle(3,ids[2].generation|KERNEL_PROC_THREAD_TARGET,KERNEL_NS_NET,&thread));
            assert(thread==&thread_net && thread_net.references==2);
            kernel_namespace_put(thread);tasks[2].net_namespace=NULL;
            assert(thread_net.references==1);
        }
        for(unsigned i=0;i<3;i++)assert(namespaces[1][i].references==1);
        assert(initial_net.references==1);
        assert(initial_cgroup.references==1);
        borrows_returned();tasks[1].credentials=kernel_credentials_initial();active->current=0;
    }
    namespace_change=0;
    setup();active->current=&tasks[1];
    struct kernel_pid_registry *child=NULL;
    assert(!process_pid_namespace_create(&scheduler.identities,&scheduler.identity_heap,&child));
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        assert(!process_pid_children_install_locked(&tasks[1],child));
    }
    struct kernel_namespace *pidns=NULL;
    uint32_t child_refs=child->references;
    assert(!kernel_proc_namespace_handle(2,ids[1].generation,
        KERNEL_NS_PID|KERNEL_PROC_PID_FOR_CHILDREN,&pidns));
    assert(!child->child_reaper && process_pid_namespace_registry(pidns)==child);
    assert(pidns->id==child->namespace_id && child->references==child_refs+1);
    kernel_namespace_put(pidns);pidns=NULL;
    assert(child->references==child_refs);
    assert(!kernel_proc_namespace_handle(2,ids[1].generation,KERNEL_NS_PID,&pidns));
    assert(process_pid_namespace_registry(pidns)==&scheduler.identities);
    kernel_namespace_put(pidns);
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        assert(!process_pid_children_install_locked(&tasks[1],&scheduler.identities));
        kernel_pid_registry_put(child);
    }
    process_identity_collect();
    assert(!scheduler.identities.retired_namespaces);
    setup();active->current=&tasks[0];
    struct kernel_credentials from=*kernel_credentials_initial(),to=from;
    from.uid=from.euid=from.suid=to.uid=to.euid=to.suid=to.fsuid=1000;
    from.gid=from.egid=from.sgid=to.gid=to.egid=to.sgid=to.fsgid=1000;
    from.fsuid=from.fsgid=2000;from.effective=from.permitted=to.effective=to.permitted=0;
    tasks[0].credentials=&from;tasks[1].credentials=&to;
    struct kernel_namespace *owners[KERNEL_NS_SLOT_COUNT]={0};
    assert(!kernel_proc_namespaces_handle(2,ids[1].generation,KERNEL_NS_UTS,0,owners));
    kernel_namespace_put(owners[1]);owners[1]=0;
    assert(kernel_proc_namespaces_handle(2,ids[1].generation,KERNEL_NS_UTS,1,owners)==-KERNEL_EACCES);
    for(unsigned i=0;i<KERNEL_NS_SLOT_COUNT;i++)assert(!owners[i]);
    borrows_returned();
    tasks[0].credentials=tasks[1].credentials=kernel_credentials_initial();active->current=0;
    puts("PASS proc combined MNT/UTS/IPC owner snapshot, selected TID, REALCREDS/FSCREDS, changed MM/credentials/PID identity/exit and returned references");
}
static void lookup_cases(void)
{
    setup();
    uint64_t token = 0; kernel_pid_t pid = 0;
    assert(!kernel_proc_process_identity(2, &token) && token == ids[1].generation);
    printf("known PID: all-task steps=%u ancestry candidates=%u\n", all_steps, ancestry_steps); fflush(stdout);
    assert(!all_steps && ancestry_steps == 1);
    assert(kernel_proc_process_identity(3, &token) == -KERNEL_ENOENT);
    assert(kernel_proc_process_identity(4, &token) == -KERNEL_ENOENT);
    assert(kernel_proc_process_identity(5, &token) == -KERNEL_ENOENT);
    assert(kernel_proc_process_identity(7, &token) == -KERNEL_ENOENT);
    const kernel_pid_t expected[] = {1, 2, 6};
    for (unsigned i = 0; i < 3; i++) {
        assert(!kernel_proc_next_process(pid, &pid, &token)); assert(pid == expected[i]);
    }
    assert(kernel_proc_next_process(pid, &pid, &token) == -KERNEL_ENOENT);
    assert(!kernel_proc_next_process(1, &pid, &token) && pid == 2);
    assert(!all_steps);
    pid = 0;
    assert(!kernel_proc_next_thread(2, ids[1].generation, pid, &pid, &token) && pid == 2);
    assert(!kernel_proc_next_thread(2, ids[1].generation, pid, &pid, &token) && pid == 3);
    assert(kernel_proc_next_thread(2, ids[1].generation, pid, &pid, &token) == -KERNEL_ENOENT);
    assert(!all_steps);
    tasks[1].state = KERNEL_THREAD_STATE_GROUP_DEAD;
    assert(!kernel_proc_process_identity(2, &token));
    assert(!kernel_proc_next_thread(2, ids[1].generation, 0, &pid, &token) && pid == 2);
    tasks[2].state = KERNEL_THREAD_STATE_EXITED;
    /* 停止执行并不撤PID/TID；真实reap前仍可观察退出线程和线程组。 */
    assert(!kernel_proc_thread_identity(2, ids[1].generation, 3, &token));
    assert(!kernel_proc_process_identity(2, &token));
    assert(!kernel_proc_next_thread(2, ids[1].generation, 2, &pid, &token) && pid == 3);
    tasks[2].retirement=1;
    assert(kernel_proc_thread_identity(2, ids[1].generation, 3, &token)==-KERNEL_ENOENT);
    tasks[2].retirement=0;
    tasks[2].group_leader=&tasks[2];
    assert(kernel_proc_thread_identity(0,0,3,&token)==-KERNEL_ENOENT);
    tasks[2].group_leader=&tasks[1];
    tasks[1].state = KERNEL_THREAD_STATE_EXITED; tasks[1].group_members = 1;
    assert(!kernel_proc_process_identity(2, &token));
    tasks[1].state = KERNEL_THREAD_STATE_READY;
    invalidate_ancestry = 1;
    assert(kernel_proc_process_identity(2, &token) == -KERNEL_ENOENT);
    borrows_returned();
    puts("PASS proc PID/TID lookup, ordered continuation, ancestry, residual/private identity, leader exit, identity recheck and returned borrows");
}
static void *remote_reset(void *unused)
{
    (void)unused; active = &cpus[1];
    pthread_barrier_wait(&action_barrier);
    { KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
      memset(actions.actions, 0, sizeof(actions.actions)); }
    pthread_barrier_wait(&action_barrier);
    return 0;
}
static void snapshot_case(void)
{
    setup(); actions = (struct kernel_signal_table){.magic = KERNEL_SIGNAL_TABLE_MAGIC};
    actions.actions[1].handler = KERNEL_SIGNAL_IGN;
    actions.actions[62].handler = 0x1000;
    tasks[1].signal_table_address = (uintptr_t)&actions;
    tasks[1].signal_pending = UINT64_C(1) << 63;
    pthread_t remote; assert(!pthread_barrier_init(&action_barrier, 0, 2));
    reset_actions = 1; assert(!pthread_create(&remote, 0, remote_reset, 0));
    struct kernel_proc_process_snapshot result;
    assert(!kernel_proc_process_snapshot(2, ids[1].generation, &result));
    kernel_credentials_put(result.credentials);result.credentials=0;
    assert(!pthread_join(remote, 0)); assert(!pthread_barrier_destroy(&action_barrier));
    printf("snapshot before remote reset: ignored=%llx caught=%llx\n",
        (unsigned long long)result.signal_ignored, (unsigned long long)result.signal_caught); fflush(stdout);
    assert(result.signal_ignored == 2 && result.signal_caught == (UINT64_C(1) << 62));
    assert(result.signal_pending == (UINT64_C(1) << 63)); borrows_returned();
    puts("PASS proc signal snapshot retains metadata captured before remote action reset");
}
static void access_case(void)
{
    setup();
    struct kernel_credentials from=*kernel_credentials_initial(),to=from;
    from.uid=from.euid=from.suid=from.fsuid=1000;from.gid=from.egid=from.sgid=from.fsgid=1000;
    from.effective=from.permitted=0;to=from;
    tasks[0].credentials=&from;tasks[1].credentials=&to;
    {KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
     assert(kernel_credentials_may_access_locked(&tasks[0],&tasks[1],1));
     kernel_exec_security_set_dumpable(tasks[1].exec_security,0);assert(!kernel_credentials_may_access_locked(&tasks[0],&tasks[1],1));
     kernel_exec_security_set_dumpable(tasks[1].exec_security,1);to.suid=1001;assert(!kernel_credentials_may_access_locked(&tasks[0],&tasks[1],1));
     to.suid=1000;to.permitted=1;assert(!kernel_credentials_may_access_locked(&tasks[0],&tasks[1],1));
     from.permitted=1;assert(kernel_credentials_may_access_locked(&tasks[0],&tasks[1],0));
     assert(!kernel_credentials_may_access_locked(&tasks[0],&tasks[1],1));
     from.effective=UINT64_C(1)<<KERNEL_CAP_SYS_PTRACE;kernel_exec_security_set_dumpable(tasks[1].exec_security,0);
     assert(kernel_credentials_may_access_locked(&tasks[0],&tasks[1],1));
     from.effective=0;assert(kernel_credentials_may_access_locked(&tasks[0],&tasks[0],1));}
    kernel_exec_security_set_dumpable(tasks[1].exec_security,1);to.permitted=0;
    struct proc_access access={0};assert(!proc_access_begin(&tasks[1],&access));
    struct kernel_credentials changed=to;tasks[1].credentials=&changed;
    assert(proc_access_check(&access)==-KERNEL_EACCES);proc_access_release(&access);
    tasks[0].credentials=tasks[1].credentials=kernel_credentials_initial();
    puts("PASS proc credentials, dumpable, capability subset and resource-generation recheck");
}
/* The MM/OFD fixtures expose capture timing; production proc code owns access checks. */
static int maps_change;
static pthread_barrier_t maps_barrier;
static struct kernel_credentials maps_from, maps_to, maps_changed;
enum kernel_mm_status kernel_mm_acquire(struct kernel_mm *out, const struct kernel_mm *source)
{
    assert(active->raw_locks && source->state == KERNEL_MM_LIVE);
    *out = *source; maps_mm_refs++; return 0;
}
enum kernel_mm_status kernel_mm_release(struct kernel_mm *mm)
{
    assert(!active->raw_locks && maps_mm_refs && (mm->record == (void *)(uintptr_t)1 || mm->record == (void *)0x111 || mm->record == (void *)0x222 || mm->record == (void *)0x333));
    maps_mm_refs--; mm->state = KERNEL_MM_RELEASED; return 0;
}
enum kernel_open_file_status kernel_open_file_release(struct kernel_open_file_description **file)
{
    assert(!active->raw_locks && maps_file_refs && (uintptr_t)*file == 3);
    maps_file_refs--; *file = 0; return 0;
}
enum kernel_mm_status kernel_mm_proc_maps_snapshot_full(const struct kernel_mm *mm,
    struct kernel_heap *heap, struct kernel_mm_proc_map **rows, uint32_t *count,
    struct kernel_mm_proc_smap **details, const struct kernel_mm *peers, size_t slots)
{
    if (details) {
        unsigned seen=0;
        for (size_t i=0;i<slots;i++) {
            if (!peers[i].record) continue;
            assert(peers[i].record==(void *)0x111 || peers[i].record==(void *)0x222);
            seen+=peers[i].record==(void *)0x111?1:2;
        }
        assert(seen==3 && maps_mm_refs==3);
    } else assert(!peers && !slots);
    assert(!active->raw_locks && maps_mm_refs && mm->record == (void *)(uintptr_t)1);
    maps_calls++;
    assert(!kernel_heap_allocate_zeroed(heap, 1,
        sizeof(**rows)+(details?sizeof(**details):0), (void **)rows));
    if (details) *details=(void *)(*rows+1);
    (*rows)[0] = (struct kernel_mm_proc_map){.start = 4096, .end = 8192,
        .file = (void *)(uintptr_t)3}; *count = 1; maps_file_refs++;
    pthread_barrier_wait(&maps_barrier); pthread_barrier_wait(&maps_barrier);
    return 0;
}
static void *maps_remote_change(void *unused)
{
    (void)unused; active = &cpus[1];
    struct kernel_exec_security *replacement = maps_change == 4 ?
        kernel_exec_security_create(&scheduler.identity_heap, 1) : 0;
    pthread_barrier_wait(&maps_barrier);
    struct kernel_exec_security *old = 0;
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        if (maps_change == 1) tasks[1].mm.record = (void *)(uintptr_t)2;
        if (maps_change == 2) tasks[1].credentials = &maps_changed;
        if (maps_change == 3) kernel_exec_security_set_dumpable(tasks[1].exec_security, 0);
        if (maps_change == 4) { old = tasks[1].exec_security; tasks[1].exec_security = replacement; }
        if (maps_change == 5) ids[1].generation++;
        if (maps_change == 6) tasks[1].proc_exiting = 1;
    }
    kernel_exec_security_put(old);
    pthread_barrier_wait(&maps_barrier);
    return 0;
}
static void maps_access_cases(void)
{
    for (int test=0;test<14;test++) {
        maps_change=test%7;
        setup(); active->current = &tasks[0];
        maps_from = *kernel_credentials_initial();
        maps_from.uid = maps_from.euid = maps_from.suid = maps_from.fsuid = 1000;
        maps_from.gid = maps_from.egid = maps_from.sgid = maps_from.fsgid = 1000;
        maps_from.effective = maps_from.permitted = 0;
        maps_to = maps_changed = maps_from;
        tasks[0].credentials = &maps_from; tasks[1].credentials = &maps_to;
        tasks[1].mm = (struct kernel_mm){.record = (void *)(uintptr_t)1, .state = KERNEL_MM_LIVE};
        tasks[2].mm = tasks[1].mm;
        tasks[0].mm = tasks[3].mm = (struct kernel_mm){.record=(void *)0x111,.state=KERNEL_MM_LIVE};
        tasks[5].mm = (struct kernel_mm){.record=(void *)0x222,.state=KERNEL_MM_LIVE};
        struct kernel_mm_proc_smap *details=NULL;
        struct kernel_mm_proc_map *rows = 0; uint32_t count = 0;
        unsigned before = maps_calls;
        kernel_exec_security_set_dumpable(tasks[1].exec_security, 0);
        assert(kernel_proc_maps_snapshot(2, ids[1].generation, &scheduler.identity_heap,
            &rows, &count, NULL) == -KERNEL_EACCES);
        assert(maps_calls == before && !rows && !maps_mm_refs && !maps_file_refs);
        kernel_exec_security_set_dumpable(tasks[1].exec_security, 1);
        assert(!pthread_barrier_init(&maps_barrier, 0, 2));
        pthread_t remote; assert(!pthread_create(&remote, 0, maps_remote_change, 0));
        int result = kernel_proc_maps_snapshot(2, ids[1].generation,
            &scheduler.identity_heap, &rows, &count, test>=7?&details:NULL);
        assert(!pthread_join(remote, 0)); assert(!pthread_barrier_destroy(&maps_barrier));
        if (!maps_change) {
            assert(!result && count == 1 && rows && maps_file_refs == 1);
            assert(!!details==(test>=7));
            assert(!kernel_open_file_release(&rows[0].file)); kernel_heap_release(&scheduler.identity_heap, rows);
        } else {
            assert(result == (maps_change >= 5 ? -KERNEL_ENOENT : -KERNEL_EACCES));
            assert(!rows && !count && !details);
        }
        assert(!maps_mm_refs && !maps_file_refs); borrows_returned();
        tasks[0].credentials = tasks[1].credentials = kernel_credentials_initial();
        active->current = 0;
    }
    puts("PASS proc maps same-capture MM owner; deny dumpability, changed MM/credentials/security/dumpable/PID generation/exit; returned task/MM/OFD owners");
}

static void memory_owner_case(void)
{
    setup();
    tasks[1].mm = (struct kernel_mm){.record = (void *)(uintptr_t)1, .state = KERNEL_MM_LIVE};
    replace_mm = 1;
    struct kernel_proc_process_snapshot snapshot;
    assert(!kernel_proc_process_snapshot(2, ids[1].generation, &snapshot));
    assert(snapshot.virtual_bytes == 123456 && snapshot.resident_pages == 7);
    assert(tasks[1].mm.record == (void *)(uintptr_t)2 && !maps_mm_refs);
    kernel_credentials_put(snapshot.credentials); borrows_returned();
    puts("PASS proc VmSize/VmRSS use captured MM owner across target MM replacement");
}

extern int kernel_task_remote_mm_acquire(int32_t,struct kernel_mm *) __attribute__((weak));
static void remote_memory_owner_case(void)
{
    assert(kernel_task_remote_mm_acquire);
    setup();active->current=&tasks[0];
    struct kernel_credentials from=*kernel_credentials_initial(),to=from;
    from.uid=from.euid=from.suid=to.uid=to.euid=to.suid=1000;
    from.gid=from.egid=from.sgid=to.gid=to.egid=to.sgid=1000;
    from.fsuid=from.fsgid=2000;to.fsuid=to.fsgid=1000;
    from.effective=from.permitted=to.effective=to.permitted=0;
    tasks[0].credentials=&from;tasks[1].credentials=&to;
    tasks[1].mm=(struct kernel_mm){.record=(void *)(uintptr_t)1,.state=KERNEL_MM_LIVE};
    struct kernel_mm owner={0};
    assert(!kernel_task_remote_mm_acquire(2,&owner)&&maps_mm_refs==1);
    tasks[1].mm.record=(void *)(uintptr_t)2;
    assert(owner.record==(void *)(uintptr_t)1&&!kernel_mm_release(&owner));
    owner=(struct kernel_mm){0};tasks[1].mm.record=(void *)(uintptr_t)1;
    kernel_exec_security_set_dumpable(tasks[1].exec_security,0);
    assert(kernel_task_remote_mm_acquire(2,&owner)==-KERNEL_EPERM&&!owner.record&&!maps_mm_refs);
    from.effective=from.permitted=UINT64_C(1)<<KERNEL_CAP_SYS_PTRACE;
    assert(!kernel_task_remote_mm_acquire(2,&owner)&&!kernel_mm_release(&owner));
    owner=(struct kernel_mm){0};tasks[1].proc_exiting=1;
    assert(kernel_task_remote_mm_acquire(2,&owner)==-KERNEL_ESRCH&&!owner.record);
    tasks[1].proc_exiting=0;tasks[1].mm.state=KERNEL_MM_RELEASED;
    assert(kernel_task_remote_mm_acquire(2,&owner)==-KERNEL_ESRCH&&!owner.record);
    assert(kernel_task_remote_mm_acquire(0,&owner)==-KERNEL_ESRCH);
    tasks[0].credentials=tasks[1].credentials=kernel_credentials_initial();
    borrows_returned();active->current=0;
    puts("PASS remote memory REALCREDS, dumpable, capability, captured old MM and returned task owners");
}

static unsigned filter_mask=0x33;
unsigned kernel_mm_coredump_filter_get(const struct kernel_mm *mm)
{assert(mm==&tasks[1].mm);return filter_mask;}
void kernel_mm_coredump_filter_set(struct kernel_mm *mm,unsigned value)
{assert(mm==&tasks[1].mm);filter_mask=value&0x1ff;}
static void filter_case(void)
{
 setup();unsigned value=0;
 tasks[1].mm.state=KERNEL_MM_LIVE;
 assert(kernel_proc_coredump_filter(2,ids[1].generation,0,&value,0)==1&&value==0x33);
 value=0xffff;assert(kernel_proc_coredump_filter(2,ids[1].generation,0,&value,1)==1&&filter_mask==511);
 assert(kernel_proc_coredump_filter(2,ids[1].generation+1,0,&value,0)==-KERNEL_ESRCH);
 tasks[1].proc_exiting=1;
 assert(!kernel_proc_coredump_filter(2,ids[1].generation,0,&value,0));
 assert(kernel_proc_coredump_filter(2,ids[1].generation,0,&value,1)==-KERNEL_ESRCH);
 tasks[1].proc_exiting=0;tasks[1].mm.state=KERNEL_MM_RELEASED;
 assert(!kernel_proc_coredump_filter(2,ids[1].generation,0,&value,0));
 tasks[1].retirement=1;
 assert(kernel_proc_coredump_filter(2,ids[1].generation,0,&value,0)==-KERNEL_ESRCH);
 borrows_returned();puts("PASS coredump_filter identity/MM lifetime and no-MM EOF/ESRCH");
}

static void comm_case(void)
{
    setup(); active->current = &tasks[1];
    const char first[16] = "thread-name";
    char name[16];
    kernel_task_comm_set(&tasks[1], first);
    kernel_task_comm_get(&tasks[1], name);
    assert(!memcmp(name, first, sizeof(name)));
    assert(!kernel_proc_comm(2, ids[1].generation, 0, name, 0));
    assert(!memcmp(name, first, sizeof(name)));
    memcpy(name, "other-thread", 13);
    assert(!kernel_proc_comm(3, ids[2].generation, 1, name, 1));
    assert(!strcmp(tasks[2].comm, "other-thread"));
    char embedded[16] = {'A', 0, 'B'};
    assert(!kernel_proc_comm(3, ids[2].generation, 1, embedded, 1));
    kernel_task_comm_get(&tasks[2], name);
    assert(name[0] == 'A');
    for (unsigned i = 1; i < sizeof(name); i++) assert(!name[i]);

    assert(kernel_proc_comm(3, ids[2].generation + 1, 1, name, 0) == -KERNEL_ESRCH);
    active->current = &tasks[0];
    assert(kernel_proc_comm(2, ids[1].generation, 0, name, 1) == -KERNEL_EINVAL);
    assert(!strcmp(tasks[1].comm, "thread-name"));
    assert(!kernel_proc_comm(2, ids[1].generation, 0, name, 0));
    tasks[1].state = KERNEL_THREAD_STATE_ZOMBIE; tasks[1].proc_exiting = 1;
    assert(!kernel_proc_comm(2, ids[1].generation, 0, name, 0));
    tasks[1].retirement = 1;
    assert(kernel_proc_comm(2, ids[1].generation, 0, name, 0) == -KERNEL_ESRCH);
    borrows_returned(); active->current = 0;
    puts("PASS comm current/selected thread, same-group update, generation, zombie and retirement");
}

static void view_task_create(struct kernel_task *task, struct kernel_task *parent,
    struct kernel_pid_registry *space, int thread)
{
    *task=(struct kernel_task){.accounted=1,.arch.user_mode=1,
        .parent=thread?NULL:parent,.limits=parent->limits,.group_members=1,
        .state=KERNEL_THREAD_STATE_READY};
    kernel_raw_lock_init(&task->files_access,KERNEL_RAW_RANK_TASK_FILES);
    task->uts_namespace=&namespaces[1][1];task->ipc_namespace=&namespaces[1][2];
    task->group_leader=thread?parent:task;
    task->group_next=task->group_previous=task;
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      assert(!process_pid_children_install_locked(parent,space)); }
    assert(!process_identity_create(task,parent,thread));
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      assert(!process_identity_admit_locked(task));
      process_identity_commit_locked(task);
      assert(!process_pid_children_install_locked(parent,process_pid_active(parent))); }
}
static void namespace_views_case(void)
{
    setup();active->current=&tasks[0];
    uint32_t root_refs=scheduler.identities.references;
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      kernel_pid_attach(&tasks[0].identities[KERNEL_PID_PGID],&ids[0],KERNEL_PID_PGID,&tasks[0]);
      kernel_pid_attach(&tasks[0].identities[KERNEL_PID_SID],&ids[0],KERNEL_PID_SID,&tasks[0]); }
    struct kernel_pid_registry *a=NULL,*b=NULL,*deep=NULL;
    assert(!process_pid_namespace_create(&scheduler.identities,&scheduler.identity_heap,&a));
    assert(!process_pid_namespace_create(&scheduler.identities,&scheduler.identity_heap,&b));
    assert(!process_pid_namespace_create(a,&scheduler.identity_heap,&deep));
    struct kernel_task inner,sibling,nested,worker;
    view_task_create(&inner,&tasks[0],a,0);
    view_task_create(&sibling,&tasks[0],b,0);
    view_task_create(&nested,&inner,deep,0);
    view_task_create(&worker,&inner,a,1);
    struct kernel_mm remote={0};
    inner.mm=(struct kernel_mm){.state=KERNEL_MM_LIVE,.record=(void *)0x111};
    sibling.mm=(struct kernel_mm){.state=KERNEL_MM_LIVE,.record=(void *)0x222};
    nested.mm=(struct kernel_mm){.state=KERNEL_MM_LIVE,.record=(void *)0x333};
    active->current=&inner;
    assert(!kernel_task_remote_mm_acquire(1,&remote) && remote.record==inner.mm.record);
    assert(!kernel_mm_release(&remote));remote=(struct kernel_mm){0};
    assert(!kernel_task_remote_mm_acquire(2,&remote) && remote.record==nested.mm.record);
    assert(!kernel_mm_release(&remote));remote=(struct kernel_mm){0};
    assert(kernel_task_remote_mm_acquire(sibling.tid,&remote)==-KERNEL_ESRCH);
    active->current=&sibling;
    assert(!kernel_task_remote_mm_acquire(1,&remote) && remote.record==sibling.mm.record);
    assert(!kernel_mm_release(&remote));remote=(struct kernel_mm){0};
    assert(kernel_task_remote_mm_acquire(2,&remote)==-KERNEL_ESRCH);
    active->current=&nested;
    assert(!kernel_task_remote_mm_acquire(1,&remote) && remote.record==nested.mm.record);
    assert(!kernel_mm_release(&remote));remote=(struct kernel_mm){0};
    inner.mm=(struct kernel_mm){0};sibling.mm=(struct kernel_mm){0};nested.mm=(struct kernel_mm){0};
    active->current=&tasks[0];
    kernel_pid_t canonical,number,tgid,tid;uint64_t generation;
    assert(!kernel_proc_view_lookup(a,1,0,0,0,&canonical,&generation) && canonical==inner.tid);
    assert(!kernel_proc_view_lookup(b,1,0,0,0,&canonical,&generation) && canonical==sibling.tid);
    assert(kernel_proc_view_lookup(deep,inner.tid,0,0,0,&canonical,&generation)==-KERNEL_ENOENT);
    assert(!kernel_proc_view_next(a,0,0,0,0,&number,&canonical,&generation) && number==1 && canonical==inner.tid);
    assert(!kernel_proc_view_next(a,1,0,0,0,&number,&canonical,&generation) && number==2 && canonical==nested.tid);
    assert(kernel_proc_view_next(a,2,0,0,0,&number,&canonical,&generation)==-KERNEL_ENOENT);
    assert(!kernel_proc_view_next(a,1,inner.tid,process_identity_generation(&inner),1,
        &number,&canonical,&generation) && number==3 && canonical==worker.tid);
    assert(kernel_proc_view_lookup(a,3,sibling.tid,process_identity_generation(&sibling),1,
        &canonical,&generation)==-KERNEL_ENOENT);
    active->current=&inner;
    struct kernel_pid_registry *mount_view=kernel_proc_view_acquire();
    assert(mount_view==a);
    unsigned retained_refs=a->references;
    kernel_proc_view_retain(mount_view);assert(a->references==retained_refs+1);
    kernel_proc_view_release(mount_view);assert(a->references==retained_refs);
    assert(!kernel_proc_view_self(mount_view,&tgid,&tid) && tgid==1 && tid==1);
    active->current=&worker;
    assert(!kernel_proc_view_self_group(mount_view,&canonical,&generation) &&
        canonical==inner.tid && generation==process_identity_generation(&inner));
    active->current=&sibling; /* inherited mount does not adopt the reader */
    assert(kernel_proc_view_self(mount_view,&tgid,&tid)==-KERNEL_ENOENT);
    assert(kernel_proc_view_self_group(mount_view,&canonical,&generation)==-KERNEL_ENOENT);
    assert(!kernel_proc_view_lookup(mount_view,1,0,0,0,&canonical,&generation) && canonical==inner.tid);
    strcpy(inner.comm,"inner");strcpy(sibling.comm,"sibling");char comm[16]={0};
    assert(!kernel_proc_comm(canonical,generation,0,comm,0) && !strcmp(comm,"inner"));
    assert(kernel_proc_comm(canonical,generation,0,comm,1)==-KERNEL_EINVAL);
    assert(!strcmp(inner.comm,"inner") && !strcmp(sibling.comm,"sibling"));
    struct kernel_ptrace_state trace={.tracer=&tasks[0]};inner.ptrace=&trace;
    struct kernel_proc_process_snapshot snap;
    assert(!kernel_proc_snapshot_in(a,inner.tid,process_identity_generation(&inner),0,&snap));
    assert(snap.pid==1 && snap.ppid==0 && snap.tracer_pid==0 && !snap.process_group && !snap.session_id);
    assert(snap.namespace_count==1 && snap.namespace_ids[0][KERNEL_PID_TID]==1);
    kernel_credentials_put(snap.credentials);
    trace.tracer=&worker;
    assert(!kernel_proc_snapshot_in(a,inner.tid,process_identity_generation(&inner),0,&snap));
    assert(snap.tracer_pid==3);kernel_credentials_put(snap.credentials);
    assert(!kernel_proc_snapshot_in(&scheduler.identities,nested.tid,process_identity_generation(&nested),0,&snap));
    assert(snap.namespace_count==3 && snap.namespace_ids[0][KERNEL_PID_TID]==nested.tid &&
        snap.namespace_ids[1][KERNEL_PID_TID]==2 && snap.namespace_ids[2][KERNEL_PID_TID]==1);
    assert(snap.namespace_ids[0][KERNEL_PID_PGID]==1 && !snap.namespace_ids[1][KERNEL_PID_PGID]);
    kernel_credentials_put(snap.credentials);
    assert(kernel_proc_snapshot_in(b,nested.tid,process_identity_generation(&nested),0,&snap)==-KERNEL_ENOENT);
    /* A /proc reader can run on a different CPU from the observed thread. */
    cpus[1].logical_id=1;
    worker.cpu=&cpus[1];
    snapshot_group_change=&worker;
    assert(!kernel_proc_snapshot_in(a,worker.tid,process_identity(&worker,KERNEL_PID_TID)->generation,1,&snap));
    assert(snap.processor==1);
    assert(worker.group_leader==&worker && snap.pid==3 && snap.tgid==1 &&
        snap.namespace_ids[0][KERNEL_PID_TGID]==1 && !inner.storage_borrows && !worker.storage_borrows);
    kernel_credentials_put(snap.credentials);
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);worker.group_leader=&inner; }
    struct kernel_namespace *ns_owners[KERNEL_NS_SLOT_COUNT]={0};
    struct kernel_pid *ns_identity=process_identity(&inner,KERNEL_PID_TID);
    kernel_task_identity_retain(ns_identity);
    assert(ns_identity->number==1 && inner.tid!=1);
    assert(!kernel_proc_namespaces_identity_handle(ns_identity,KERNEL_NS_PID|KERNEL_NS_UTS|KERNEL_NS_IPC|KERNEL_NS_NET,ns_owners));
    assert(ns_owners[1]==inner.uts_namespace && ns_owners[2]==inner.ipc_namespace &&
        process_pid_namespace_registry(ns_owners[3])==a);
    assert(ns_owners[KERNEL_NS_SLOT_NET]==&initial_net);
    for(unsigned i=0;i<KERNEL_NS_SLOT_COUNT;i++){kernel_namespace_put(ns_owners[i]);ns_owners[i]=NULL;}
    struct kernel_proc_fdinfo info={0};
    struct kernel_pid *retained=process_identity(&nested,KERNEL_PID_TID);
    kernel_task_identity_retain(retained);
    proc_pidfd_numbers(retained,&scheduler.identities,&info);
    assert(info.pid==nested.tid && info.namespace_count==3 && info.namespace_ids[1]==2 && info.namespace_ids[2]==1);
    proc_pidfd_numbers(retained,a,&info);
    assert(info.pid==2 && info.namespace_count==2 && info.namespace_ids[1]==1);
    proc_pidfd_numbers(retained,b,&info);
    assert(info.pid==0 && !info.namespace_count);
    /* A read opened before role transfer cannot report the stale task. */
    uint64_t old=process_identity_generation(&inner);
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      kernel_pid_transfer(&inner.identities[KERNEL_PID_TGID],&worker.identities[KERNEL_PID_TGID],&worker); }
    assert(proc_task_snapshot(&inner,old,0,&snap,a)==-KERNEL_ENOENT);
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      kernel_pid_transfer(&worker.identities[KERNEL_PID_TGID],&inner.identities[KERNEL_PID_TGID],&inner); }
    inner.ptrace=NULL;
    active->current=&tasks[0];
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      kernel_pid_registry_disable(a);kernel_pid_registry_disable(b);kernel_pid_registry_disable(deep);
      process_identity_release_locked(&worker);process_identity_release_locked(&nested);
      process_identity_release_locked(&inner);process_identity_release_locked(&sibling);
      kernel_pid_registry_put(deep);kernel_pid_registry_put(a);kernel_pid_registry_put(b); }
    assert(kernel_proc_namespaces_identity_handle(ns_identity,KERNEL_NS_PID,ns_owners)==-KERNEL_ENOENT);
    for(unsigned i=0;i<KERNEL_NS_SLOT_COUNT;i++)assert(!ns_owners[i]);
    kernel_task_identity_put(ns_identity);
    proc_pidfd_numbers(retained,a,&info);
    assert(info.pid==-1 && !info.namespace_count);
    kernel_task_identity_put(retained);
    process_identity_collect();
    assert(mount_view->references==1 && !mount_view->numbers->allocated && !mount_view->accepting);
    assert(kernel_proc_view_next(mount_view,0,0,0,0,&number,&canonical,&generation)==-KERNEL_ENOENT);
    kernel_proc_view_release(mount_view);
    assert(scheduler.identities.references==root_refs && !scheduler.identities.retired && !scheduler.identities.retired_namespaces);
    { KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
      kernel_pid_detach(&tasks[0].identities[KERNEL_PID_PGID]);kernel_pid_detach(&tasks[0].identities[KERNEL_PID_SID]); }
    borrows_returned();active->current=NULL;
    puts("PASS proc fixed mount view: nested/sibling same PID, thread membership, inherited reader, TracerPid TID, namespace columns, role transfer and dead mount owner reclamation");
}

int main(int argc, char **argv)
{
    active = &cpus[0]; kernel_cpu_initialize(active, 0, 0); kernel_cpu_initialize(&cpus[1], 1, 0);
    kernel_raw_lock_init(&kernel_wait_domain, KERNEL_RAW_RANK_SCHEDULER);
    if (argc > 1 && !strcmp(argv[1], "comm")) {comm_case();filter_case();}
    else if (argc > 1 && !strcmp(argv[1], "remote-mm")) remote_memory_owner_case();
    else if (argc > 1 && !strcmp(argv[1], "snapshot")) snapshot_case();
    else {namespace_views_case();lookup_cases();access_case();maps_access_cases();memory_owner_case();thread_resources_case();namespace_handles_case();}
    for(unsigned i=0;i<6;i++)kernel_exec_security_put(tasks[i].exec_security);
    return 0;
}
