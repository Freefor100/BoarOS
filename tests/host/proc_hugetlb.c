/* Production proc routing/control parser with modeled hstate provider. Pool
 * custody/reservation behavior is exercised separately by the hstate tests. */
#define main proc_other_main
#include "proc_sysvipc.c"
#undef main
static struct kernel_hstate_snapshot huge_model={.order=ARCH_MMU_HUGE_ORDER};
static unsigned writes;
static struct kernel_credentials current_credentials;
const struct kernel_credentials *kernel_credentials_current(void)
{ return &current_credentials; }
int kernel_credentials_capable(const struct kernel_credentials *credentials,unsigned capability)
{ return (credentials->effective & (UINT64_C(1)<<capability)) != 0; }
int kernel_hstate_default_snapshot(struct physical_page_allocator *allocator,
    struct kernel_hstate_snapshot *out)
{ (void)allocator; *out=huge_model; return 0; }
int kernel_hstate_set_default_pool(struct kernel_heap *h,uint64_t count)
{
    assert(h==&heap); writes++;
    huge_model.total=huge_model.free=huge_model.persistent=count>4?4:count;
    return 0;
}
int kernel_hstate_set_overcommit(struct kernel_heap *h,uint64_t count)
{ assert(h==&heap);huge_model.overcommit=count;return 0; }
static int adjustment;
int kernel_proc_oom_adjust(kernel_pid_t p,uint64_t i,int t,int *v,int w)
{
    assert(p==42 && i==7 && !t);
    if(w)adjustment=*v;else *v=adjustment;
    return 0;
}
#ifndef PROC_FILTER_PROVIDER
int kernel_proc_coredump_filter(kernel_pid_t p,uint64_t i,int t,unsigned *v,int w)
{(void)p;(void)i;(void)t;(void)v;(void)w;abort();}
#endif
/* Other generated controls are outside the large-page fixture. */
int kernel_netns_ipv4_redirect_control(enum kernel_ipv4_redirect_control c,unsigned k,int w,unsigned *v)
{ (void)c;(void)k;(void)w;(void)v;abort(); }
int kernel_netns_ipv4_tag_control(unsigned k,int w,int32_t *v)
{ (void)k;(void)w;(void)v;abort(); }
int kernel_netns_igmp_control(enum kernel_igmp_control c,unsigned k,int w,unsigned *v)
{ (void)c;(void)k;(void)w;(void)v;abort(); }
unsigned kernel_socket_buffer_max(int s){ (void)s;abort(); }
int kernel_set_socket_buffer_max(int s,unsigned v){ (void)s;(void)v;abort(); }
int kernel_userns_control(struct kernel_namespace *ns,enum kernel_userns_control kind,int write,
    const struct kernel_credentials *opener,uint64_t *offset,char *data,size_t capacity,size_t *count)
{ (void)ns; (void)kind; (void)write; (void)opener; (void)offset; (void)data; (void)capacity; (void)count; abort(); }
int kernel_proc_timerslack(kernel_pid_t p, uint64_t i, uint64_t *v, int w)
{ (void)p; (void)i; (void)v; (void)w; abort(); }
unsigned kernel_keys_quota_get(enum kernel_key_quota q) { (void)q; abort(); }
static unsigned limits[KERNEL_INOTIFY_LIMIT_COUNT];
unsigned kernel_inotify_limit_get(enum kernel_inotify_limit q) {return limits[q];}
void kernel_inotify_limit_set(enum kernel_inotify_limit q,unsigned v) {limits[q]=v;}
unsigned kernel_fanotify_limit_get(struct kernel_namespace *ns,enum kernel_fan_limit kind)
{ (void)ns;(void)kind;abort(); }
void kernel_fanotify_limit_set(struct kernel_namespace *ns,enum kernel_fan_limit kind,unsigned v)
{ (void)ns;(void)kind;(void)v;abort(); }
int kernel_userns_capable(const struct kernel_credentials *cred,const struct kernel_namespace *ns,unsigned cap)
{ (void)ns;return kernel_credentials_capable(cred,cap); }
int kernel_keys_quota_set(enum kernel_key_quota q, unsigned v) { (void)q; (void)v; abort(); }
size_t kernel_keys_user_stats_from(uint64_t first, struct kernel_key_user_stats *rows, size_t count)
{ (void)first; (void)rows; (void)count; abort(); }
uint64_t kernel_aio_quota(int maximum) { (void)maximum; abort(); }
void kernel_aio_set_max(uint64_t maximum) { (void)maximum; abort(); }
unsigned kernel_vfs_cache_pressure(void) { abort(); }
void kernel_vfs_set_cache_pressure(unsigned value) { (void)value; abort(); }
void kernel_vfs_drop_caches(struct physical_page_allocator *allocator, unsigned mask)
{ (void)allocator; (void)mask; abort(); }
static unsigned compactions;
void kernel_memory_compact(struct physical_page_allocator *allocator)
{ assert(allocator==heap.page_allocator);compactions++; }
uint64_t physical_page_total(const struct physical_page_allocator *a) { (void)a;abort(); }
int kernel_credentials_in_group(const struct kernel_credentials *cred,uint32_t gid)
{ (void)cred;(void)gid;abort(); }
int kernel_proc_may_inspect(kernel_pid_t pid,uint64_t id,int thread)
{ (void)pid;(void)id;(void)thread;abort(); }
int kernel_vfs_lease_break_time(void) { abort(); }
void kernel_vfs_set_lease_break_time(int seconds) { (void)seconds; abort(); }
struct kernel_namespace *kernel_task_ipc_namespace(void) { return &ipc_namespace; }
uint32_t kernel_userns_id_down(const struct kernel_namespace *ns,int g,uint32_t first,uint32_t count)
{ (void)g; assert(!ns && count==1); return first; }
uint64_t kernel_pipe_user_limit(int hard) { (void)hard; abort(); }
void kernel_pipe_set_user_limit(int hard,uint64_t pages) { (void)hard; (void)pages; abort(); }
uint32_t kernel_pipe_max_size(void) { abort(); }
int kernel_pipe_set_max_size(uint64_t limit) { (void)limit; abort(); }
int kernel_ipc_limit_read(const struct kernel_ipc_limits *limits, enum kernel_ipc_limit which,
    uint64_t *value)
{ (void)limits; (void)which; (void)value; abort(); }
int kernel_ipc_limit_set(struct kernel_ipc_limits *limits, enum kernel_ipc_limit which,
    uint64_t value)
{ (void)limits; (void)which; (void)value; abort(); }
int kernel_proc_comm(kernel_pid_t p,uint64_t i,int t,char n[16],int w)
{(void)p;(void)i;(void)t;(void)n;(void)w;abort();}
struct kernel_namespace *kernel_task_uts_namespace(void){abort();}
int kernel_uts_name_write(struct kernel_namespace *ns,enum kernel_uts_name name,uint64_t off,const char *text,size_t len)
{(void)ns;(void)name;(void)off;(void)text;(void)len;abort();}
void kernel_uts_snapshot(struct kernel_namespace *ns,struct kernel_utsname *out)
{(void)ns;(void)out;abort();}
uint64_t kernel_sched_rr_slice_ns(void){abort();}
int kernel_sched_rr_slice_set_ms(int64_t value){(void)value;abort();}
int kernel_bpf_unprivileged_get(void){abort();}
int kernel_bpf_unprivileged_set(unsigned value){(void)value;abort();}
void kernel_scheduler_rt_bandwidth_get(int64_t *p,int64_t *r){(void)p;(void)r;abort();}
int kernel_scheduler_rt_bandwidth_set(int r,int64_t value){(void)r;(void)value;abort();}
int kernel_proc_fdinfo_access(kernel_pid_t p,uint64_t i){(void)p;(void)i;abort();}
int kernel_proc_same_group(kernel_pid_t p,uint64_t i,int t){(void)p;(void)i;(void)t;abort();}
int kernel_vfs_dac_permission(uint32_t m,uint32_t u,uint32_t g,unsigned a,const struct kernel_credentials *c)
{(void)m;(void)u;(void)g;(void)a;(void)c;abort();}
#ifndef PROC_HUGE_NO_MAIN
int main(void)
{
    uint64_t inode;uint32_t mode;
    struct procfs_mount proc={0};
    struct kernel_vfs_instance instance={.heap=&heap,.backend_data=&proc};
    assert(!proc_lookup(&instance,PROC_FS_INODE,"inotify",7,&inode,&mode));
    assert(inode==PROC_INOTIFY_INODE && mode==(KERNEL_VFS_S_IFDIR|0555));
    for (unsigned i=0;i<KERNEL_INOTIFY_LIMIT_COUNT;i++) {
        const char *name=proc_inotify_limit_names[i];
        assert(!proc_lookup(&instance,PROC_INOTIFY_INODE,name,strlen(name),&inode,&mode));
        assert(mode==(KERNEL_VFS_S_IFREG|0644));
        struct kernel_vfs_node control={.inode=inode,.instance=&instance};
        struct kernel_credentials user={.euid=123};
        assert(proc_permission(&control,&user,2)==-KERNEL_EACCES);
        char text[]="528\n";
        uint64_t off=0;size_t n=0;
        assert(!proc_control(&control,NULL,1,&off,text,4,&n) && n==4 && limits[i]==528);
        off=0;text[0]=0;
        assert(!proc_control(&control,NULL,0,&off,text,4,&n) && n==4 && !memcmp(text,"528\n",4));
        off=0;
        assert(proc_control(&control,NULL,1,&off,"-1",2,&n)==-KERNEL_EINVAL && limits[i]==528);
        assert(!proc_control(&control,NULL,1,&off,"0",1,&n) && !limits[i]);
    }
    assert(!proc_lookup(&instance,PROC_SYS_INODE,"vm",2,&inode,&mode) && inode==PROC_VM_INODE);
    assert(!proc_lookup(&instance,PROC_VM_INODE,"overcommit_memory",17,&inode,&mode));
    assert(inode==PROC_OVERCOMMIT_MEMORY_INODE && mode==(KERNEL_VFS_S_IFREG|0444));
    {
        struct kernel_vfs_node control={.inode=inode,.instance=&instance};
        struct kernel_credentials reader={.euid=1000};
        assert(!proc_permission(&control,&reader,4));
        assert(proc_permission(&control,&reader,2)==-KERNEL_EACCES);
        reader.euid=0;
        assert(proc_permission(&control,&reader,2)==-KERNEL_EACCES);
        uint64_t off=0;size_t n=0;char text[8];
        assert(!proc_control(&control,NULL,0,&off,text,1,&n) && n==1 && text[0]=='1');
        assert(!proc_control(&control,NULL,0,&off,text,1,&n) && !n);
        off=0;
        assert(!proc_control(&control,NULL,0,&off,text,sizeof(text),&n) &&
            n==2 && !memcmp(text,"1\n",2));
        off=0;
        assert(proc_control(&control,NULL,1,&off,"0",1,&n)==-KERNEL_EACCES && !n);
    }
    assert(!proc_lookup(&instance,PROC_VM_INODE,"nr_hugepages",12,&inode,&mode) && inode==PROC_NR_HUGEPAGES_INODE && mode==(KERNEL_VFS_S_IFREG|0644));
    struct kernel_vfs_node node={.inode=inode,.instance=&instance};
    struct kernel_credentials cred={.euid=123,.effective=UINT64_MAX};
    assert(proc_permission(&node,&cred,2)==-KERNEL_EACCES);
    assert(!proc_permission(&node,&cred,4));cred.euid=0;assert(!proc_permission(&node,&cred,6));
    uint64_t offset=0;size_t count=0;char data[24]={0};
    assert(!proc_control(&node,NULL,0,&offset,data,sizeof(data),&count) && count==2 && !memcmp(data,"0\n",2));
    assert(!writes);
    offset=0;memcpy(data,"9\n",2);
    assert(!proc_control(&node,NULL,1,&offset,data,2,&count) && count==2 && huge_model.total==4);
    offset=0;memset(data,0,sizeof(data));
    assert(!proc_control(&node,NULL,0,&offset,data,sizeof(data),&count) && count==2 && !memcmp(data,"4\n",2));
    offset=0;memcpy(data,"-1\n",3);assert(proc_control(&node,NULL,1,&offset,data,3,&count)==-KERNEL_EINVAL);
    offset=0;memcpy(data,"0x2\n",4);assert(!proc_control(&node,NULL,1,&offset,data,4,&count) && huge_model.total==2);
    offset=4;memcpy(data,"4\n",2);assert(!proc_control(&node,NULL,1,&offset,data,2,&count) && huge_model.total==2);
    assert(writes==2);
    assert(!proc_lookup(&instance,PROC_VM_INODE,"nr_overcommit_hugepages",23,&inode,&mode) &&
        inode==PROC_OVERCOMMIT_HUGE_INODE && mode==(KERNEL_VFS_S_IFREG|0644));
    node.inode=inode;
    offset=0;memcpy(data,"17\n",3);
    assert(!proc_control(&node,NULL,1,&offset,data,3,&count) && huge_model.overcommit==17 &&
        huge_model.persistent==2 && huge_model.total==2);
    offset=0;memset(data,0,sizeof(data));
    assert(!proc_control(&node,NULL,0,&offset,data,sizeof(data),&count) && count==3 && !memcmp(data,"17\n",3));
    assert(!proc_lookup(&instance,PROC_VM_INODE,"compact_memory",14,&inode,&mode) &&
        inode==PROC_COMPACT_MEMORY_INODE && mode==(KERNEL_VFS_S_IFREG|0200));
    node.inode=inode;
    assert(!proc_permission(&node,&cred,2) && proc_permission(&node,&cred,4)==-KERNEL_EACCES);
    cred.euid=123;assert(proc_permission(&node,&cred,2)==-KERNEL_EACCES);cred.euid=0;
    offset=0;memcpy(data,"0\n",2);
    assert(proc_control(&node,NULL,1,&offset,data,2,&count)==-KERNEL_EINVAL && !compactions);
    memcpy(data,"1\n",2);
    assert(!proc_control(&node,NULL,1,&offset,data,2,&count) && count==2 && compactions==1);
    assert(!proc_lookup(&instance,PROC_KERNEL_INODE,"tainted",7,&inode,&mode) && inode==PROC_TAINTED_INODE);
    node.inode=inode;
    offset=0;memcpy(data,"64\n",3);
    assert(proc_control(&node,NULL,1,&offset,data,3,&count)==-KERNEL_EPERM);
    current_credentials.effective=UINT64_C(1)<<KERNEL_CAP_SYS_ADMIN;
    assert(!proc_control(&node,NULL,1,&offset,data,3,&count) && count==3);
    offset=0;memcpy(data,"0\n",2);
    assert(!proc_control(&node,NULL,1,&offset,data,2,&count));
    offset=0;
    assert(!proc_control(&node,NULL,0,&offset,data,sizeof(data),&count) && count==3 && !memcmp(data,"64\n",3));
    puts("proc huge pool: path, EUID permissions, zero-without-create, actual partial growth and parse verified");
}

#endif
