#include <kernel/net_namespace.h>
#include "bpf_fs.h"
#include <arch/mmu.h>
#if defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/mte.h>
#endif
#include <kernel/block.h>
#include <kernel/bpf.h>
#include <kernel/cpu.h>
#include <arch/smp.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/hugetlb.h>
#include <string.h>
static char *number(char *out,uint64_t n)
{char digits[20];unsigned count=0;do{digits[count++]=(char)('0'+n%10);n/=10;}while(n);while(count)*out++=digits[--count];return out;}

static int block_stat_snapshot(uint64_t device, uint64_t generation, struct kernel_heap *heap,
    char **buffer, size_t *length)
{
    struct kernel_block_usage usage;
    int error = kernel_block_stat(device, generation, &usage);
    if (error) return error;
    uint64_t fields[KERNEL_BLOCK_STAT_FIELDS];
    kernel_block_stat_values(&usage, fields);
    char *data;
    if (kernel_heap_allocate(heap, sizeof(fields) / sizeof(fields[0]) * 21U, (void **)&data))
        return -KERNEL_ENOMEM;
    char *end = data;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        if (i) *end++ = ' ';
        end = number(end, fields[i]);
    }
    *end++ = '\n';
    *buffer = data;
    *length = (size_t)(end - data);
    return 0;
}

enum huge_attribute { HUGE_TOTAL, HUGE_FREE, HUGE_RESERVED, HUGE_SURPLUS, HUGE_OVERCOMMIT };

static int huge_snapshot(uint64_t key,uint64_t generation,struct kernel_heap *heap,
    char **buffer,size_t *length)
{
    (void)generation;
    struct kernel_hstate_snapshot pool;
    int error=kernel_hstate_default_snapshot(heap->page_allocator,&pool);
    if(error)return error;
    const uint64_t counts[]={pool.total,pool.free,pool.reserved,pool.surplus,pool.overcommit};
    char *data;
    if(kernel_heap_allocate(heap,21,(void **)&data))return -KERNEL_ENOMEM;
    char *end=number(data,counts[key]);
    *end++='\n';
    *buffer=data;
    *length=(size_t)(end-data);
    return 0;
}

static int huge_store(uint64_t key,uint64_t generation,struct kernel_heap *heap,
    const char *data,size_t length)
{
    (void)generation;
    if(data[length-1]=='\n')length--;
    size_t i=length && data[0]=='+';
    if(i==length)return -KERNEL_EINVAL;
    uint64_t pages=0;
    for(;i<length;i++) {
        unsigned digit=(unsigned char)data[i]-'0';
        if(digit>9)return -KERNEL_EINVAL;
        if(pages>(UINT64_MAX-digit)/10)return -KERNEL_ERANGE;
        pages=pages*10+digit;
    }
    return key==HUGE_OVERCOMMIT ? kernel_hstate_set_overcommit(heap,pages) :
        kernel_hstate_set_default_pool(heap,pages);
}

#if defined(BOAROS_ARCH_AARCH64)
static const char *const mte_mode_names[] = {
    [AARCH64_MTE_SYNC] = "sync",
    [AARCH64_MTE_ASYNC] = "async",
    [AARCH64_MTE_ASYMM] = "asymm",
};

static int mte_preferred_snapshot(uint64_t cpu, uint64_t generation, struct kernel_heap *heap,
    char **out, size_t *length)
{
    (void)generation;
    const char *mode = mte_mode_names[aarch64_mte_preferred_mode((unsigned)cpu)];
    size_t count = strlen(mode);
    if (kernel_heap_allocate(heap, count + 1, (void **)out)) return -KERNEL_ENOMEM;
    memcpy(*out, mode, count);
    (*out)[count] = '\n';
    *length = count + 1;
    return 0;
}

static int mte_preferred_store(uint64_t cpu, uint64_t generation, struct kernel_heap *heap,
    const char *data, size_t length)
{
    (void)generation;
    (void)heap;
    /* sysfs passes a terminated string to the device attribute. */
    size_t count = 0;
    while (count < length && data[count]) ++count;
    length = count;
    if (length && data[length - 1] == '\n') --length;
    for (unsigned mode = AARCH64_MTE_SYNC; mode <= AARCH64_MTE_ASYMM; ++mode)
        if (strlen(mte_mode_names[mode]) == length && !memcmp(data, mte_mode_names[mode], length))
            return aarch64_mte_set_preferred_mode((unsigned)cpu, mode);
    return -KERNEL_EINVAL;
}
#endif

enum {
    SYSFS_ROOT=1,SYSFS_DEVICES=2,SYSFS_CPU=4,SYSFS_FS=10,
    SYSFS_BLOCK=16,SYSFS_DEV=17,SYSFS_DEV_BLOCK=18,SYSFS_CLASS=19,SYSFS_CLASS_BLOCK=20,SYSFS_CLASS_NET=21,
    SYSFS_CGROUP=22,
};
#if defined(BOAROS_ARCH_AARCH64)
enum { SYSFS_EXTRA_CPU_NODES = BOAROS_MAX_CPUS };
#else
enum { SYSFS_EXTRA_CPU_NODES = 0 };
#endif
enum sysfs_block_kind {
    SYS_DISK, SYS_QUEUE, SYS_CLASS_LINK, SYS_DEV_LINK,
    SYS_DEV_NUMBER, SYS_SIZE, SYS_RO, SYS_PARTITION, SYS_START, SYS_UEVENT,
    SYS_STAT, SYS_LOGICAL_SIZE, SYS_DMA_ALIGNMENT,
    SYS_NET_INTERFACE, SYS_NET_ADDRESS, SYS_NET_MTU,
};
#define SYS_KIND_BITS 5U
#define SYS_KIND_MASK ((1U<<SYS_KIND_BITS)-1U)
/* The last kind identifies perf event-source nodes instead of block generations. */
#define SYS_PMU_INODE(index) (BPF_METADATA_DYNAMIC|((uint64_t)(index)<<SYS_KIND_BITS)|SYS_KIND_MASK)
enum sysfs_pmu_index {
    SYS_PMU_BUS, SYS_PMU_SOURCE, SYS_PMU_DEVICES, SYS_PMU_LINK,
    SYS_PMU_SOFTWARE, SYS_PMU_TYPE,
#if defined(BOAROS_ARCH_AARCH64)
    SYS_PMU_BREAKPOINT_LINK, SYS_PMU_BREAKPOINT, SYS_PMU_BREAKPOINT_TYPE,
#endif
};
static const struct sysfs_pmu_entry {
    uint64_t parent;
    uint32_t mode;
    const char *name;
    const char *text;
} pmu_entries[] = {
    [SYS_PMU_BUS] = {SYSFS_ROOT, KERNEL_VFS_S_IFDIR|0555, "bus", NULL},
    [SYS_PMU_SOURCE] = {SYS_PMU_INODE(SYS_PMU_BUS), KERNEL_VFS_S_IFDIR|0555, "event_source", NULL},
    [SYS_PMU_DEVICES] = {SYS_PMU_INODE(SYS_PMU_SOURCE), KERNEL_VFS_S_IFDIR|0555, "devices", NULL},
    [SYS_PMU_LINK] = {SYS_PMU_INODE(SYS_PMU_DEVICES), KERNEL_VFS_S_IFLNK|0777,
        "software", "../../../devices/software"},
    [SYS_PMU_SOFTWARE] = {SYSFS_DEVICES, KERNEL_VFS_S_IFDIR|0555, "software", NULL},
    [SYS_PMU_TYPE] = {SYS_PMU_INODE(SYS_PMU_SOFTWARE), KERNEL_VFS_S_IFREG|0444, "type", "1\n"},
#if defined(BOAROS_ARCH_AARCH64)
    [SYS_PMU_BREAKPOINT_LINK] = {SYS_PMU_INODE(SYS_PMU_DEVICES), KERNEL_VFS_S_IFLNK|0777,
        "breakpoint", "../../../devices/breakpoint"},
    [SYS_PMU_BREAKPOINT] = {SYSFS_DEVICES, KERNEL_VFS_S_IFDIR|0555, "breakpoint", NULL},
    [SYS_PMU_BREAKPOINT_TYPE] = {SYS_PMU_INODE(SYS_PMU_BREAKPOINT), KERNEL_VFS_S_IFREG|0444, "type", "5\n"},
#endif
};

struct sysfs_block_entry {
    const char *name;
    enum sysfs_block_kind kind;
    bool partition;
};
static const struct sysfs_block_entry disk_entries[]={
    {"dev",SYS_DEV_NUMBER,false},{"size",SYS_SIZE,false},{"ro",SYS_RO,false},
    {"partition",SYS_PARTITION,true},{"start",SYS_START,true},{"uevent",SYS_UEVENT,false},
    {"stat",SYS_STAT,false},{"queue",SYS_QUEUE,false},
};
static const struct sysfs_block_entry queue_entries[]={
    {"logical_block_size",SYS_LOGICAL_SIZE,false},{"dma_alignment",SYS_DMA_ALIGNMENT,false},
};

static uint64_t sys_block_inode(uint64_t generation,enum sysfs_block_kind kind)
{
    return BPF_METADATA_DYNAMIC | (generation<<SYS_KIND_BITS) | kind;
}

static uint64_t sys_generation(uint64_t inode)
{
    return (inode&~BPF_METADATA_DYNAMIC)>>SYS_KIND_BITS;
}

static const struct sysfs_pmu_entry *sys_pmu_metadata(uint64_t inode)
{
    uint64_t index=sys_generation(inode);
    return index<sizeof(pmu_entries)/sizeof(*pmu_entries)?&pmu_entries[index]:NULL;
}

static bool sys_pmu_inode(uint64_t inode)
{
    return (inode&(BPF_METADATA_DYNAMIC|SYS_KIND_MASK))==(BPF_METADATA_DYNAMIC|SYS_KIND_MASK);
}

static int sys_pmu_lookup(uint64_t parent,const char *name,size_t length,uint64_t *inode,uint32_t *mode)
{
    if (sys_pmu_inode(parent)) {
        const struct sysfs_pmu_entry *directory=sys_pmu_metadata(parent);
        if (!directory) return -KERNEL_ENOENT;
        if ((directory->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR) return -KERNEL_ENOTDIR;
    }
    for (unsigned i=0;i<sizeof(pmu_entries)/sizeof(*pmu_entries);i++) {
        const struct sysfs_pmu_entry *entry=&pmu_entries[i];
        if (entry->parent==parent && strlen(entry->name)==length && !memcmp(entry->name,name,length)) {
            *inode=SYS_PMU_INODE(i);
            *mode=entry->mode;
            return 0;
        }
    }
    return -KERNEL_ENOENT;
}

static uint32_t sys_kind_mode(enum sysfs_block_kind kind)
{
    if (kind==SYS_DISK || kind==SYS_QUEUE) return KERNEL_VFS_S_IFDIR|0555U;
    if (kind==SYS_DEV_LINK || kind==SYS_CLASS_LINK) return KERNEL_VFS_S_IFLNK|0777U;
    return KERNEL_VFS_S_IFREG|0444U;
}

static uint32_t sys_major(uint64_t number) { return (number>>8)&0xfffU; }
static uint32_t sys_minor(uint64_t number) { return (number&0xffU)|((number>>12)&0xfff00U); }

static char *sys_dev_name(char *out,uint64_t dev)
{
    out=number(out,sys_major(dev));
    *out++=':';
    return number(out,sys_minor(dev));
}

static int sys_parse_number(const char *name,size_t length,uint64_t *number)
{
    if (length<3 || length>12) return -KERNEL_ENOENT;
    uint32_t parts[2]={0};
    unsigned field=0,digits=0;
    for (size_t i=0;i<length;i++) {
        if (name[i]==':' && !field && digits) { field=1;digits=0;continue; }
        unsigned digit=(unsigned char)name[i]-'0';
        if (digit>9 || (digits && !parts[field]) || parts[field]>104857U)
            return -KERNEL_ENOENT;
        parts[field]=parts[field]*10U+digit;
        digits++;
    }
    if (!field || !digits || parts[0]>0xfffU || parts[1]>0xfffffU) return -KERNEL_ENOENT;
    *number=((uint64_t)parts[0]<<8)|(parts[1]&0xffU)|((uint64_t)(parts[1]&0xfff00U)<<12);
    return 0;
}

static bool present(const struct sysfs_block_entry *entry,const struct kernel_block_identity_snapshot *device)
{
    if (entry->partition) return device->parent_generation!=0;
    if (entry->kind==SYS_QUEUE) return !device->parent_generation;
    if (entry->kind==SYS_DMA_ALIGNMENT) return kernel_block_user_dio_alignment(device->sector)!=0;
    return true;
}

static bool sys_net_inode(uint64_t inode)
{
    unsigned kind=inode&SYS_KIND_MASK;
    return (inode&BPF_METADATA_DYNAMIC) && kind>=SYS_NET_INTERFACE && kind<=SYS_NET_MTU;
}

static uint32_t sys_net_mode(unsigned kind)
{ return kind==SYS_NET_INTERFACE ? KERNEL_VFS_S_IFDIR|0555 : KERNEL_VFS_S_IFREG|0444; }

static int sys_lookup(uint64_t parent,const char *name,size_t length,uint64_t *inode,uint32_t *mode)
{
    if (parent==SYSFS_ROOT || parent==SYSFS_DEVICES || sys_pmu_inode(parent))
        return sys_pmu_lookup(parent,name,length,inode,mode);
    if (parent==SYSFS_CLASS_NET) {
        unsigned key=kernel_netns_interface_find_key(name,length);
        if (!key) return -KERNEL_ENOENT;
        *inode=sys_block_inode(key,SYS_NET_INTERFACE);
        *mode=sys_net_mode(SYS_NET_INTERFACE);
        return 0;
    }
    if (sys_net_inode(parent)) {
        if ((parent&SYS_KIND_MASK)!=SYS_NET_INTERFACE) return -KERNEL_ENOTDIR;
        unsigned key=(unsigned)sys_generation(parent),mtu;
        uint8_t mac[6];
        if (kernel_netns_interface_metadata(key,&mtu,mac)) return -KERNEL_ENOENT;
        unsigned kind;
        if (length==7 && !memcmp(name,"address",7)) kind=SYS_NET_ADDRESS;
        else if (length==3 && !memcmp(name,"mtu",3)) kind=SYS_NET_MTU;
        else return -KERNEL_ENOENT;
        *inode=sys_block_inode(key,kind);
        *mode=sys_net_mode(kind);
        return 0;
    }
    struct kernel_block_identity_snapshot device;
    enum sysfs_block_kind kind=SYS_DISK;
    if (parent==SYSFS_DEV_BLOCK) {
        kind=SYS_DEV_LINK;
        uint64_t number;
        if (sys_parse_number(name,length,&number) ||
            kernel_block_identity_by_number(number,&device)) return -KERNEL_ENOENT;
    } else if (parent==SYSFS_CLASS_BLOCK || parent==SYSFS_BLOCK) {
        if (kernel_block_identity_find(name,length,&device)) return -KERNEL_ENOENT;
        if (parent==SYSFS_CLASS_BLOCK) kind=SYS_CLASS_LINK;
        else if (device.parent_generation) return -KERNEL_ENOENT;
    } else if (parent&BPF_METADATA_DYNAMIC) {
        unsigned parent_kind=parent&SYS_KIND_MASK;
        if (parent_kind!=SYS_DISK && parent_kind!=SYS_QUEUE) return -KERNEL_ENOTDIR;
        if (kernel_block_identity_get(sys_generation(parent),&device)) return -KERNEL_ENOENT;
        const struct sysfs_block_entry *entries=parent_kind==SYS_QUEUE?queue_entries:disk_entries;
        unsigned count=parent_kind==SYS_QUEUE?sizeof(queue_entries)/sizeof(*queue_entries):
            sizeof(disk_entries)/sizeof(*disk_entries);
        unsigned i=0;
        for (;i<count;i++) {
            if (strlen(entries[i].name)==length && !memcmp(entries[i].name,name,length) &&
                present(&entries[i],&device)) break;
        }
        if (i==count) {
            if (parent_kind!=SYS_DISK || device.parent_generation) return -KERNEL_ENOENT;
            uint64_t generation=device.generation;
            if (kernel_block_identity_find(name,length,&device) || device.parent_generation!=generation)
                return -KERNEL_ENOENT;
        } else kind=entries[i].kind;
    } else return -KERNEL_ENOENT;
    *inode=sys_block_inode(device.generation,kind);
    *mode=sys_kind_mode(kind);
    return 0;
}

static int emit_entry(uint64_t cookie,uint64_t node,uint32_t mode,const char *text,size_t length,
    uint64_t *next,uint64_t *inode,uint8_t *type,char *name,size_t capacity)
{
    if (capacity<=length) return -KERNEL_ERANGE;
    memcpy(name,text,length);
    name[length]=0;
    *next=cookie;
    *inode=node;
    unsigned filetype=mode&KERNEL_VFS_S_IFMT;
    *type=filetype==KERNEL_VFS_S_IFDIR?4:filetype==KERNEL_VFS_S_IFLNK?10:8;
    return 1;
}

static int sys_pmu_entry(uint64_t directory,uint64_t position,uint64_t *next,uint64_t *inode,
    uint8_t *type,char *name,size_t size)
{
    if (sys_pmu_inode(directory)) {
        const struct sysfs_pmu_entry *parent=sys_pmu_metadata(directory);
        if (!parent) return -KERNEL_ENOENT;
        if ((parent->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR) return -KERNEL_ENOTDIR;
        if (position<2)
            return emit_entry(position+1,position?parent->parent:directory,KERNEL_VFS_S_IFDIR,
                position?"..":".",position+1,next,inode,type,name,size);
    }
    for (unsigned i=0;i<sizeof(pmu_entries)/sizeof(*pmu_entries);i++) {
        const struct sysfs_pmu_entry *entry=&pmu_entries[i];
        /* Root and devices enumerate built-in entries before the PMU children. */
        uint64_t cookie=(UINT64_C(1)<<32)+i;
        if (entry->parent==directory && position<=cookie)
            return emit_entry(cookie+1,SYS_PMU_INODE(i),entry->mode,entry->name,strlen(entry->name),
                next,inode,type,name,size);
    }
    return 0;
}

static int sys_entry(uint64_t directory,uint64_t position,uint64_t *next,uint64_t *inode,
    uint8_t *type,char *name,size_t size)
{
    if (directory==SYSFS_ROOT || directory==SYSFS_DEVICES || sys_pmu_inode(directory))
        return sys_pmu_entry(directory,position,next,inode,type,name,size);
    if (directory==SYSFS_CLASS_NET || sys_net_inode(directory)) {
        if (position<2) return emit_entry(position+1,position ?
            (directory==SYSFS_CLASS_NET ? SYSFS_CLASS : SYSFS_CLASS_NET) : directory,
            KERNEL_VFS_S_IFDIR,position ? ".." : ".",position+1,next,inode,type,name,size);
        if (directory==SYSFS_CLASS_NET) {
            if (position-2>=KERNEL_NET_INTERFACE_KEY_LIMIT) return 0;
            char entry[16];
            unsigned key=kernel_netns_interface_next_key((unsigned)(position-2),entry);
            return key ? emit_entry(key+2,sys_block_inode(key,SYS_NET_INTERFACE),sys_net_mode(SYS_NET_INTERFACE),
                entry,strlen(entry),next,inode,type,name,size) : 0;
        }
        if ((directory&SYS_KIND_MASK)!=SYS_NET_INTERFACE) return -KERNEL_ENOTDIR;
        if (position>3) return 0;
        unsigned kind=position==2 ? SYS_NET_ADDRESS : SYS_NET_MTU;
        return emit_entry(position+1,sys_block_inode(sys_generation(directory),kind),sys_net_mode(kind),
            position==2 ? "address" : "mtu",position==2 ? 7 : 3,next,inode,type,name,size);
    }
    uint64_t generation=0;
    bool whole_disk=directory==SYSFS_BLOCK;
    enum sysfs_block_kind entry_kind=directory==SYSFS_DEV_BLOCK?SYS_DEV_LINK:
        directory==SYSFS_CLASS_BLOCK?SYS_CLASS_LINK:SYS_DISK;
    if (directory&BPF_METADATA_DYNAMIC) {
        unsigned kind=directory&SYS_KIND_MASK;
        if (kind!=SYS_DISK && kind!=SYS_QUEUE) return -KERNEL_ENOTDIR;
        struct kernel_block_identity_snapshot disk;
        generation=sys_generation(directory);
        int error=kernel_block_identity_get(generation,&disk);
        if (error) return error;
        if (position<2) {
            uint64_t parent=kind==SYS_QUEUE?sys_block_inode(generation,SYS_DISK):
                disk.parent_generation?sys_block_inode(disk.parent_generation,SYS_DISK):SYSFS_BLOCK;
            return emit_entry(position+1,position?parent:directory,KERNEL_VFS_S_IFDIR,
                position?"..":".",position+1,next,inode,type,name,size);
        }
        const struct sysfs_block_entry *entries=kind==SYS_QUEUE?queue_entries:disk_entries;
        unsigned count=kind==SYS_QUEUE?sizeof(queue_entries)/sizeof(*queue_entries):
            sizeof(disk_entries)/sizeof(*disk_entries);
        position-=2;
        while (position<count) {
            const struct sysfs_block_entry *item=&entries[position++];
            if (!present(item,&disk)) continue;
            return emit_entry(position+2,sys_block_inode(generation,item->kind),sys_kind_mode(item->kind),
                item->name,strlen(item->name),next,inode,type,name,size);
        }
        if (kind==SYS_QUEUE || disk.parent_generation) return 0;
        position-=count;
        position+=2;
        generation=disk.generation;
    } else if (!whole_disk && directory!=SYSFS_CLASS_BLOCK && directory!=SYSFS_DEV_BLOCK) {
        return 0;
    }
    uint64_t after=position-2;
    struct kernel_block_identity_snapshot device;
    while (kernel_block_identity_next(after,&device)) {
        after=device.generation;
        if ((generation && generation!=device.parent_generation) ||
            (whole_disk && device.parent_generation)) continue;
        char label[32];
        size_t length;
        if (entry_kind==SYS_DEV_LINK) length=sys_dev_name(label,device.number)-label;
        else {
            if (!kernel_block_device_name(device.number,label)) continue;
            length=strlen(label);
        }
        uint64_t cookie=after+2;
        if (generation) cookie+=sizeof(disk_entries)/sizeof(*disk_entries);
        return emit_entry(cookie,sys_block_inode(after,entry_kind),sys_kind_mode(entry_kind),
            label,length,next,inode,type,name,size);
    }
    return 0;
}

static int sys_stat(uint64_t inode,struct kernel_vfs_stat *stat)
{
    uint32_t mode;
    if (sys_pmu_inode(inode)) {
        const struct sysfs_pmu_entry *entry=sys_pmu_metadata(inode);
        if (!entry) return -KERNEL_ENOENT;
        mode=entry->mode;
    } else if (sys_net_inode(inode)) {
        unsigned mtu;
        uint8_t mac[6];
        int error=kernel_netns_interface_metadata((unsigned)sys_generation(inode),&mtu,mac);
        if (error) return error;
        mode=sys_net_mode(inode&SYS_KIND_MASK);
    } else {
        struct kernel_block_identity_snapshot device;
        int error=kernel_block_identity_get(sys_generation(inode),&device);
        if (error) return error;
        mode=sys_kind_mode(inode&SYS_KIND_MASK);
    }
    unsigned type=mode&KERNEL_VFS_S_IFMT;
    *stat=(struct kernel_vfs_stat){.ino=inode,.mode=mode,.blksize=BOAROS_PAGE_SIZE,
        .nlink=type==KERNEL_VFS_S_IFDIR?2:1,.size=type==KERNEL_VFS_S_IFREG?BOAROS_PAGE_SIZE:0};
    return 0;
}

static int sys_readlink(uint64_t inode,char *user,size_t capacity,size_t *length)
{
    if (sys_pmu_inode(inode)) {
        const struct sysfs_pmu_entry *entry=sys_pmu_metadata(inode);
        if (!entry) return -KERNEL_ENOENT;
        if ((entry->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFLNK) return -KERNEL_EINVAL;
        size_t size=strlen(entry->text);
        *length=size<capacity?size:capacity;
        memcpy(user,entry->text,*length);
        return 0;
    }
    struct kernel_block_identity_snapshot disk;
    int error=kernel_block_identity_get(sys_generation(inode),&disk);
    if (error) return error;
    unsigned kind=inode&SYS_KIND_MASK;
    if (kind!=SYS_CLASS_LINK && kind!=SYS_DEV_LINK) return -KERNEL_EINVAL;
    char path[80]="../../block/";
    char *end=path+strlen(path);
    if (disk.parent_number) {
        if (!kernel_block_device_name(disk.parent_number,end)) return -KERNEL_ENOENT;
        end+=strlen(end);
        *end++='/';
    }
    if (!kernel_block_device_name(disk.number,end)) return -KERNEL_ENOENT;
    end+=strlen(end);
    *length=(size_t)(end-path)<capacity ? (size_t)(end-path) : capacity;
    memcpy(user,path,*length);
    return 0;
}

static int sys_snapshot(uint64_t inode,struct kernel_heap *heap,char **out,size_t *length)
{
    if (sys_pmu_inode(inode)) {
        const struct sysfs_pmu_entry *entry=sys_pmu_metadata(inode);
        if (!entry) return -KERNEL_ENOENT;
        if ((entry->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG) return -KERNEL_EINVAL;
        *length=strlen(entry->text);
        if (kernel_heap_allocate(heap,*length,(void **)out)) return -KERNEL_ENOMEM;
        memcpy(*out,entry->text,*length);
        return 0;
    }
    if (sys_net_inode(inode)) {
        unsigned kind=inode&SYS_KIND_MASK,mtu;
        uint8_t mac[6];
        int error=kernel_netns_interface_metadata((unsigned)sys_generation(inode),&mtu,mac);
        if (error) return error;
        char text[21],*end=text;
        if (kind==SYS_NET_MTU) end=number(end,mtu);
        else if (kind==SYS_NET_ADDRESS) {
            static const char hex[]="0123456789abcdef";
            for (unsigned i=0;i<6;i++) {
                if (i) *end++=':';
                *end++=hex[mac[i]>>4];
                *end++=hex[mac[i]&15];
            }
        } else return -KERNEL_EISDIR;
        *end++='\n';
        *length=(size_t)(end-text);
        if (kernel_heap_allocate(heap,*length,(void **)out)) return -KERNEL_ENOMEM;
        memcpy(*out,text,*length);
        return 0;
    }
    struct kernel_block_identity_snapshot disk;
    int error=kernel_block_identity_get(sys_generation(inode),&disk);
    if (error) return error;
    enum sysfs_block_kind kind=inode&SYS_KIND_MASK;
    if (kind==SYS_STAT) return block_stat_snapshot(disk.number,disk.generation,heap,out,length);
    char text[192], *end=text;
    switch (kind) {
    case SYS_DEV_NUMBER:end=sys_dev_name(end,disk.number);break;
    case SYS_SIZE:end=number(end,disk.capacity/512);break;
    case SYS_RO:end=number(end,disk.read_only);break;
    case SYS_START:end=number(end,disk.start/512);break;
    case SYS_PARTITION:end=number(end,sys_minor(disk.number)-sys_minor(disk.parent_number));break;
    case SYS_LOGICAL_SIZE:end=number(end,disk.sector);break;
    case SYS_DMA_ALIGNMENT:end=number(end,kernel_block_user_dio_alignment(disk.sector)-1);break;
    case SYS_UEVENT:
        memcpy(end,"MAJOR=",6);end=number(end+6,sys_major(disk.number));
        memcpy(end,"\nMINOR=",7);end=number(end+7,sys_minor(disk.number));
        memcpy(end,"\nDEVNAME=",9);end+=9;
        if (!kernel_block_device_name(disk.number,end)) return -KERNEL_ENOENT;
        end+=strlen(end);
        memcpy(end,"\nDEVTYPE=",9);end+=9;
        if (disk.parent_generation) {
            memcpy(end,"partition\nPARTN=",16);end+=16;
            end=number(end,sys_minor(disk.number)-sys_minor(disk.parent_number));
        } else {memcpy(end,"disk",4);end+=4;}
        break;
    default:return -KERNEL_EINVAL;
    }
    *end++='\n';
    *length=(size_t)(end-text);
    if (kernel_heap_allocate(heap,*length,(void **)out))return -KERNEL_ENOMEM;
    memcpy(*out,text,*length);
    return 0;
}

static const struct bpf_fs_dynamic sys_dynamic={
    .lookup=sys_lookup,.entry=sys_entry,.stat=sys_stat,.snapshot=sys_snapshot,.readlink=sys_readlink,
};

int kernel_sysfs_mount(struct kernel_heap *heap,uint64_t flags,struct kernel_vfs_mount **out)
{
    char possible[32],online[BOAROS_MAX_CPUS*12+2];char *p=number(possible,0),*o=online;
    unsigned count=kernel_cpu_get_boot_count();
    if(count>1){*p++='-';p=number(p,count-1);}*p++='\n';
    for(unsigned j=0;j<count;j++) {
#if BOAROS_MAX_CPUS > 1
        struct kernel_cpu *cpu=arch_smp_cpu(j);if(!cpu || !kernel_cpu_online(cpu))continue;
#endif
        if(o!=online)*o++=',';
        o=number(o,j);
    }
    *o++='\n';uint32_t size;const void *btf=kernel_bpf_kernel_btf(&size);
    if(!btf)return -KERNEL_ENOENT;
    char huge_name[sizeof("hugepages-")+20+sizeof("kB")];
    memcpy(huge_name,"hugepages-",sizeof("hugepages-")-1);
    char *huge_end=number(huge_name+sizeof("hugepages-")-1,ARCH_MMU_HUGE_SIZE/1024);
    memcpy(huge_end,"kB",sizeof("kB"));
    enum { SYSFS_MM_INODE=13, SYSFS_HUGEPAGES_INODE, SYSFS_HUGE_SIZE_INODE };
#define DIR(p,n) {p,n,0,0,KERNEL_VFS_S_IFDIR|0555,0}
#define FILE(p,n,d,s) {p,n,d,s,KERNEL_VFS_S_IFREG|0444,0}
    enum { BASE_ENTRIES = SYSFS_CGROUP - SYSFS_ROOT, BASE_ATTRIBUTES = HUGE_OVERCOMMIT + 1 };
    struct bpf_fs_entry entries[BASE_ENTRIES + SYSFS_EXTRA_CPU_NODES]={
        DIR(SYSFS_ROOT,"devices"),DIR(SYSFS_DEVICES,"system"),DIR(3,"cpu"),
        FILE(SYSFS_CPU,"possible",possible,(size_t)(p-possible)),FILE(SYSFS_CPU,"online",online,(size_t)(o-online)),
        DIR(1,"kernel"),DIR(7,"btf"),{8,"vmlinux",btf,size,KERNEL_VFS_S_IFREG|0444,1},
        DIR(SYSFS_ROOT,"fs"),DIR(SYSFS_FS,"bpf"),DIR(7,"tracing"),
        DIR(7,"mm"),DIR(SYSFS_MM_INODE,"hugepages"),DIR(SYSFS_HUGEPAGES_INODE,huge_name),
        DIR(1,"block"),DIR(1,"dev"),DIR(SYSFS_DEV,"block"),DIR(1,"class"),
        DIR(SYSFS_CLASS,"block"),DIR(SYSFS_CLASS,"net"),DIR(SYSFS_FS,"cgroup"),
    };
    struct bpf_fs_attribute attributes[BASE_ATTRIBUTES + SYSFS_EXTRA_CPU_NODES]={
        {.parent=SYSFS_HUGE_SIZE_INODE,.name="nr_hugepages",.key=HUGE_TOTAL,
            .snapshot=huge_snapshot,.store=huge_store},
        {.parent=SYSFS_HUGE_SIZE_INODE,.name="free_hugepages",.key=HUGE_FREE,.snapshot=huge_snapshot},
        {.parent=SYSFS_HUGE_SIZE_INODE,.name="resv_hugepages",.key=HUGE_RESERVED,.snapshot=huge_snapshot},
        {.parent=SYSFS_HUGE_SIZE_INODE,.name="surplus_hugepages",.key=HUGE_SURPLUS,.snapshot=huge_snapshot},
        {.parent=SYSFS_HUGE_SIZE_INODE,.name="nr_overcommit_hugepages",.key=HUGE_OVERCOMMIT,
            .snapshot=huge_snapshot,.store=huge_store},
    };
    size_t entry_count = BASE_ENTRIES, attribute_count = BASE_ATTRIBUTES;
#if defined(BOAROS_ARCH_AARCH64)
    char cpu_names[BOAROS_MAX_CPUS][sizeof("cpu") + 10];
    if (aarch64_user_mte_level()) {
        for (unsigned cpu = 0; cpu < count; ++cpu) {
            char *name = cpu_names[cpu];
            memcpy(name, "cpu", 3);
            *number(name + 3, cpu) = 0;
            entries[entry_count++] = (struct bpf_fs_entry)DIR(SYSFS_CPU, name);
            attributes[attribute_count++] = (struct bpf_fs_attribute){
                .parent = entry_count + SYSFS_ROOT, .name = "mte_tcf_preferred", .key = cpu,
                .snapshot = mte_preferred_snapshot, .store = mte_preferred_store,
            };
        }
    }
#endif
#undef DIR
#undef FILE
    return bpf_metadata_mount_dynamic(heap,flags,0x62656572,entries,entry_count,
        attributes,attribute_count,&sys_dynamic,out);
}
