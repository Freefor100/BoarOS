#include "vfs_objects.h"
#include <kernel/block.h>
#include <kernel/errno.h>
#include <kernel/file_mapping.h>
#include <kernel/page_cache.h>
#include <kernel/time.h>
#include <arch/context.h>
#include "../third_party/lwext4/include/misc/tree.h"
#include <string.h>

/* FAT stores a file's address in its directory entry. Live identities have a
 * separate number: moving/removing that entry must not retarget an open fd. */
struct fat_inode {
    RB_ENTRY(fat_inode) by_id;
    RB_ENTRY(fat_inode) by_entry;
    uint64_t id, entry, parent, first_slot;
    uint32_t first, tail, clusters, size, mode, handles;
    uint32_t cursor, cursor_index;
    uint64_t direct_limit; /* Linux FAT mmu_private: initialized allocation frontier. */
    uint8_t slots, linked, measured, times_dirty, attribute_read_only;
    struct kernel_vfs_timespec atime, mtime, ctime;
    struct fat_inode *retired_next;
};
RB_HEAD(fat_id_tree, fat_inode);
RB_HEAD(fat_entry_tree, fat_inode);
struct fat_mount {
    struct kernel_vfs_instance instance;
    struct kernel_vfs_mount *mount;
    struct kernel_block_device *block;
    struct kernel_mutex metadata;
    struct kernel_vfat_options options;
    struct fat_id_tree inodes;
    struct fat_entry_tree entries;
    struct fat_inode *retired_inodes;
    uint64_t next_id, fat_start, data_start, fat_bytes, sector_at;
    uint64_t fat_cached_at[2];
    uint64_t handle_epoch;
    uint32_t sectors, sector_size, cluster_size, cluster_count, root_cluster;
    uint32_t free_clusters, next_free, fsinfo, backup_boot;
    uint32_t recorded_free, recorded_next;
    unsigned fats, active_fat, mirrored;
    size_t zero_bytes;
    bool pending_flush;
    int error, prepared;
    uint8_t *sector, *fat_sectors, *zeros;
};
static int id_compare(const struct fat_inode *a, const struct fat_inode *b)
{ return (a->id > b->id) - (a->id < b->id); }
static int entry_compare(const struct fat_inode *a, const struct fat_inode *b)
{ return (a->entry > b->entry) - (a->entry < b->entry); }
RB_GENERATE_INTERNAL(fat_id_tree, fat_inode, by_id, id_compare, static inline)
RB_GENERATE_INTERNAL(fat_entry_tree, fat_inode, by_entry, entry_compare, static inline)
static const struct kernel_vfs_backend fat_ops;

int kernel_vfat_option(struct kernel_vfat_options *options, const char *key, size_t key_length,
    const char *value, size_t value_length)
{
    if (!value || !value_length) return -KERNEL_EINVAL;
    bool mask = key_length == 5;
    unsigned base = mask ? 8U : 10U;
    uint32_t number = 0;
    for (size_t i = value[0] == '+'; i < value_length; i++) {
        unsigned digit = (unsigned char)value[i] - '0';
        if (digit >= base || number > (UINT32_MAX - digit) / base) return -KERNEL_EINVAL;
        number = number * base + digit;
    }
    if (value_length == 1 && value[0] == '+') return -KERNEL_EINVAL;
    if (mask) number &= 0777U;
    else if (number == UINT32_MAX) return -KERNEL_EINVAL;
    if (key_length == 3 && !memcmp(key,"uid",3)) options->uid = number;
    else if (key_length == 3 && !memcmp(key,"gid",3)) options->gid = number;
    else if (mask && !memcmp(key,"umask",5)) options->fmask = options->dmask = number;
    else if (mask && !memcmp(key,"fmask",5)) options->fmask = number;
    else if (mask && !memcmp(key,"dmask",5)) options->dmask = number;
    else return -KERNEL_EINVAL;
    return 0;
}

static uint32_t fat_mode(const struct fat_mount *m, bool directory, bool read_only)
{
    if (directory) return KERNEL_VFS_S_IFDIR | (0777U & ~m->options.dmask);
    return KERNEL_VFS_S_IFREG | ((read_only ? 0555U : 0777U) & ~m->options.fmask);
}
static struct kernel_vfs_timespec from_dos(uint16_t date, uint16_t clock);
static struct fat_mount *fm(struct kernel_vfs_instance *i) { return i->backend_data; }
int kernel_vfat_mount_options(const struct kernel_vfs_mount *mount, struct kernel_vfat_options *options)
{
    struct kernel_vfs_instance *instance = mount->private_data;
    if (instance->ops != &fat_ops) return 0;
    *options = fm(instance)->options;
    return 1;
}
static struct fat_inode *fi(struct kernel_vfs_node *n) { return n->backend_data; }
static uint16_t le16(const uint8_t *p) { return p[0] | (uint16_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }
static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static int alloc(struct fat_mount *m, size_t size, void **out)
{
    enum kernel_heap_status r = kernel_heap_allocate_zeroed(m->instance.heap, 1, size, out);
    return r == KERNEL_HEAP_STATUS_OK ? 0 : r == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
}
static void dispose(struct fat_mount *m, void *p)
{ if (p) kernel_heap_release(m->instance.heap, p); }
static void retire_inode(struct fat_mount *m, struct fat_inode *i)
{
    struct fat_inode *head = __atomic_load_n(&m->retired_inodes, __ATOMIC_ACQUIRE);
    do { i->retired_next = head; }
    while (!__atomic_compare_exchange_n(&m->retired_inodes, &head, i, 1, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE));
}
static void collect_retired(struct fat_mount *m)
{
    /* close_node may run inside reclaim. It only transfers the dead handle;
     * the next metadata owner removes its index and releases memory. */
    struct fat_inode *i = __atomic_exchange_n(&m->retired_inodes, 0, __ATOMIC_ACQ_REL);
    while (i) {
        struct fat_inode *next = i->retired_next;
        if (__atomic_load_n(&i->handles, __ATOMIC_ACQUIRE) || i->linked || i->first || i->clusters ||
            RB_REMOVE(fat_id_tree, &m->inodes, i) != i) __builtin_trap();
        dispose(m, i); i = next;
    }
}
static struct kernel_vfs_timespec now(void)
{
    uint64_t ns = kernel_time_realtime_ns();
    return (struct kernel_vfs_timespec){ns / 1000000000U, ns % 1000000000U};
}
static int fail(struct fat_mount *m, int error)
{
    if (error == -KERNEL_EIO || error == -KERNEL_EUCLEAN)
        __atomic_store_n(&m->error, error, __ATOMIC_RELEASE);
    return error;
}
static int block_error(enum kernel_block_status s)
{
    return s == KERNEL_BLOCK_STATUS_OK ? 0 :
           s == KERNEL_BLOCK_STATUS_READ_ONLY ? -KERNEL_EROFS :
           s == KERNEL_BLOCK_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
}
static int sector_read(struct fat_mount *m, uint64_t at, void *buffer)
{ return fail(m, block_error(kernel_block_read_at(m->block, at, buffer, m->sector_size))); }
static int sector_write(struct fat_mount *m, uint64_t at, const void *buffer)
{
    int r = fail(m, block_error(kernel_block_write_at(m->block, at, buffer, m->sector_size)));
    if (!r) m->pending_flush = true;
    if (r || (at == m->sector_at && buffer != m->sector)) m->sector_at = UINT64_MAX;
    return r;
}
#define FAT_TRANSFER_BYTES 131072U
static int bytes(struct fat_mount *m, uint64_t at, void *buffer, size_t size, int write)
{
    while (size) {
        uint64_t base = at & ~((uint64_t)m->sector_size - 1);
        size_t start = at - base, n = m->sector_size - start;
        if (n > size) n = size;
        int r = 0;
        if (start || n != m->sector_size) {
            if (m->sector_at != base) {
                r = sector_read(m, base, m->sector);
                if (r) { m->sector_at = UINT64_MAX; return r; }
                m->sector_at = base;
            }
            if (write) {
                if (memcmp(m->sector + start, buffer, n)) {
                    memcpy(m->sector + start, buffer, n);
                    r = sector_write(m, base, m->sector);
                }
            } else memcpy(buffer, m->sector + start, n);
        } else {
            n = size & ~((size_t)m->sector_size - 1);
            if (n > FAT_TRANSFER_BYTES) n = FAT_TRANSFER_BYTES;
            r = fail(m, block_error(write ? kernel_block_write_at(m->block, at, buffer, n)
                                          : kernel_block_read_at(m->block, at, buffer, n)));
            /* A run can overwrite the cached sector in its middle. Drop the
             * old image even on error: the device may have written a prefix. */
            if (write && m->sector_at >= at && m->sector_at - at < n)
                m->sector_at = UINT64_MAX;
            if (write && !r) m->pending_flush = true;
        }
        if (r) return r;
        at += n; buffer = (uint8_t *)buffer + n; size -= n;
    }
    return 0;
}
static int valid_cluster(struct fat_mount *m, uint32_t c)
{ return c >= 2 && c - 2 < m->cluster_count; }
static uint64_t cluster_at(struct fat_mount *m, uint32_t c)
{ return m->data_start + (uint64_t)(c - 2) * m->cluster_size; }

static int fat_sector(struct fat_mount *m,unsigned copy,uint32_t cluster,uint8_t **entry)
{
    uint64_t offset=cluster*4ULL;
    size_t in=offset&(m->sector_size-1U);
    uint64_t sector=m->fat_start+copy*m->fat_bytes+offset-in;
    uint8_t *buffer=m->fat_sectors+(size_t)copy*m->sector_size;
    if (m->fat_cached_at[copy]!=sector) {
        int result=sector_read(m,sector,buffer);
        m->fat_cached_at[copy]=result?UINT64_MAX:sector;
        if (result) return result;
    }
    *entry=buffer+in;
    return 0;
}

static int fat_get(struct fat_mount *m, uint32_t c, uint32_t *value)
{
    uint8_t *entry;
    if (c >= m->cluster_count + 2) return fail(m, -KERNEL_EUCLEAN);
    int r = fat_sector(m,m->active_fat,c,&entry);
    if (!r) *value = le32(entry) & 0x0fffffff;
    return r;
}
static int fat_set_run(struct fat_mount *m,uint32_t first,unsigned length,uint32_t value,
    bool chain,uint32_t prefix_tail)
{
    uint8_t *entries[2]={0};
    for (unsigned j = 0; j < m->fats; j++) {
        if (!m->mirrored && j != m->active_fat) continue;
        int r=fat_sector(m,j,first,&entries[j]);
        if (r) return r;
    }
    struct kernel_block_span spans[2];
    unsigned count=0;
    for (unsigned j=0;j<m->fats;j++) {
        uint8_t *entry=entries[j];
        if (!entry) continue;
        bool changed=false;
        if (prefix_tail) {
            uint8_t *tail=m->fat_sectors+(size_t)j*m->sector_size+
                ((size_t)prefix_tail*4U & (m->sector_size-1U));
            uint32_t previous=le32(tail);
            uint32_t updated=(previous&0xf0000000U)|first;
            if (updated!=previous) { put32(tail,updated); changed=true; }
        }
        for (unsigned i=0;i<length;i++,entry+=4) {
            uint32_t previous=le32(entry);
            uint32_t next=chain && i+1<length ? first+i+1 : value;
            uint32_t updated=(previous&0xf0000000U)|next;
            if (updated!=previous) {
                put32(entry,updated);
                changed=true;
            }
        }
        if (!changed) continue;
        spans[count++]=(struct kernel_block_span){m->fat_cached_at[j],
            m->fat_sectors+(size_t)j*m->sector_size,m->sector_size};
    }
    if (!count) return 0;
    int result=fail(m,block_error(count==1 ?
        kernel_block_write_at(m->block,spans[0].offset,spans[0].buffer,spans[0].size) :
        kernel_block_write_batch(m->block,spans,count)));
    if (result) m->fat_cached_at[0]=m->fat_cached_at[1]=UINT64_MAX;
    else m->pending_flush=true;
    return result;
}
static int fat_set(struct fat_mount *m,uint32_t cluster,uint32_t value)
{ return fat_set_run(m,cluster,1,value,false,0); }

static int next_cluster(struct fat_mount *m, uint32_t c, uint32_t *next)
{
    uint32_t v; int r = fat_get(m, c, &v);
    if (r) return r;
    if (v >= 0x0ffffff8) v = 0;
    else if (!valid_cluster(m, v)) return fail(m, -KERNEL_EUCLEAN);
    *next = v; return 0;
}
static int measure(struct fat_mount *m, struct fat_inode *i)
{
    if (i->measured) return 0;
    uint32_t c = i->first, slow = c, fast = c, count = 0, tail = 0;
    while (c) {
        if (!valid_cluster(m, c) || ++count > m->cluster_count) return fail(m, -KERNEL_EUCLEAN);
        tail = c;
        int r = next_cluster(m, c, &c); if (r) return r;
        if (slow) { r = next_cluster(m, slow, &slow); if (r) return r; }
        if (fast) { r = next_cluster(m, fast, &fast); if (r) return r; }
        if (fast) { r = next_cluster(m, fast, &fast); if (r) return r; }
        if (slow && slow == fast) return fail(m, -KERNEL_EUCLEAN);
    }
    if ((uint64_t)count * m->cluster_size < i->size) return fail(m, -KERNEL_EUCLEAN);
    i->clusters = count; i->tail = tail; i->measured = 1;
    return 0;
}
static int cluster_index(struct fat_mount *m, struct fat_inode *i, uint32_t index, uint32_t *out)
{
    int r = measure(m, i); if (r) return r;
    if (index >= i->clusters) return fail(m, -KERNEL_EUCLEAN);
    uint32_t c = i->first, at = 0;
    if (i->cursor && i->cursor_index <= index) { c = i->cursor; at = i->cursor_index; }
    while (at++ < index) { r = next_cluster(m, c, &c); if (r) return r; }
    if (!c) return fail(m, -KERNEL_EUCLEAN);
    i->cursor = c; i->cursor_index = index; *out = c; return 0;
}
static int clear_new_clusters(struct fat_mount *m,uint32_t first,unsigned count)
{
    uint64_t offset=cluster_at(m,first);
    size_t size=(size_t)count*m->cluster_size;
    enum kernel_block_status status=kernel_block_zero_range(m->block,offset,size,0);
    if (status!=KERNEL_BLOCK_STATUS_UNSUPPORTED) {
        if (m->sector_at>=offset && m->sector_at-offset<size) m->sector_at=UINT64_MAX;
        if (!status) m->pending_flush=true;
        return fail(m,block_error(status));
    }
    struct kernel_block_span spans[8];
    while (size) {
        if (size<=m->zero_bytes) return bytes(m,offset,m->zeros,size,1);
        uint64_t start=offset;
        unsigned nr=0;
        do {
            size_t length=size<m->zero_bytes?size:m->zero_bytes;
            spans[nr++]=(struct kernel_block_span){offset,m->zeros,length};
            size-=length;
            offset+=length;
        } while (size && nr<sizeof(spans)/sizeof(spans[0]));
        status=kernel_block_write_batch(m->block,spans,nr);
        if (m->sector_at>=start && m->sector_at<offset) m->sector_at=UINT64_MAX;
        if (status) return fail(m,block_error(status));
        m->pending_flush=true;
    }
    return 0;
}

static int grow_run(struct fat_mount *m,struct fat_inode *inode,uint32_t requested)
{
    if (!m->free_clusters) return -KERNEL_ENOSPC;
    unsigned transfer=FAT_TRANSFER_BYTES/m->cluster_size;
    if (!transfer) transfer=1;
    if (requested>transfer) requested=transfer;
    unsigned per_sector=m->sector_size/sizeof(uint32_t);
    uint32_t c = m->next_free;
    if (!valid_cluster(m, c)) c = 2;
    for (uint32_t n = 0; n < m->cluster_count; n++) {
        uint32_t value; int r = fat_get(m, c, &value); if (r) return r;
        if (!value) {
            unsigned limit=per_sector-c%per_sector;
            if (limit>requested) limit=requested;
            unsigned length=1;
            while (length<limit && valid_cluster(m,c+length)) {
                r=fat_get(m,c+length,&value);
                if (r) return r;
                if (value) break;
                length++;
            }
            if (m->free_clusters<length) return fail(m,-KERNEL_EUCLEAN);
            /* Initialize data before publishing the new chain. Only then
             * may the old tail acquire its link to the new first cluster. */
            uint32_t tail=inode->tail;
            uint32_t same_sector_tail=tail/per_sector==c/per_sector ? tail : 0;
            r=clear_new_clusters(m,c,length);
            if (!r) r=fat_set_run(m,c,length,0x0fffffff,true,same_sector_tail);
            if (r) return r;
            m->free_clusters-=length;
            m->next_free=c+length;
            if (tail && !same_sector_tail) {
                r=fat_set(m,tail,c);
                if (r) return r;
            }
            if (!tail) inode->first=c;
            inode->tail=c+length-1;
            inode->clusters+=length;
            return 0;
        }
        if (++c == m->cluster_count + 2) c = 2;
    }
    return -KERNEL_ENOSPC;
}
static int grow_chain(struct fat_mount *m, struct fat_inode *i, uint32_t count)
{
    int r = measure(m, i); if (r) return r;
    while (i->clusters < count) {
        r=grow_run(m,i,count-i->clusters);
        if (r) return r;
    }
    return 0;
}
static int free_chain(struct fat_mount *m, uint32_t c)
{
    uint32_t remaining=m->cluster_count;
    const unsigned entries=m->sector_size/sizeof(uint32_t);
    while (c) {
        unsigned limit=entries-c%entries;
        if (limit>remaining) limit=remaining;
        if (!limit) return fail(m,-KERNEL_EUCLEAN);
        unsigned length=0;
        uint32_t next;
        do {
            int result=next_cluster(m,c+length,&next);
            if (result) return result;
            length++;
        } while (length<limit && next==c+length);
        /* All links in the run have been read before either mirror changes. */
        int result=fat_set_run(m,c,length,0,false,0);
        if (result) return result;
        m->free_clusters+=length;
        if (c<m->next_free) m->next_free=c;
        remaining-=length;
        c=next;
    }
    return 0;
}
static int trim_chain(struct fat_mount *m, struct fat_inode *i, uint32_t count)
{
    int r = measure(m, i); if (r || count >= i->clusters) return r;
    uint32_t rest = i->first, tail = 0;
    if (count) {
        r = cluster_index(m, i, count - 1, &tail); if (r) return r;
        r = next_cluster(m, tail, &rest); if (r) return r;
        r = fat_set(m, tail, 0x0fffffff); if (r) return r;
    } else i->first = 0;
    i->clusters = count; i->tail = tail; i->cursor = 0;
    return free_chain(m, rest);
}
static int chain_fragment(struct fat_mount *m,struct fat_inode *i,uint64_t at,
    size_t count,uint64_t *disk,size_t *length)
{
    *length=0;
    uint32_t c;
    int result=cluster_index(m,i,at/m->cluster_size,&c);
    if (result) return result;
    size_t in=at%m->cluster_size,n=m->cluster_size-in;
    if (count>FAT_TRANSFER_BYTES) count=FAT_TRANSFER_BYTES;
    if (n>count) n=count;
    uint32_t last=c;
    while (n<count && (in+n)%m->cluster_size==0) {
        uint32_t next;
        result=cluster_index(m,i,(at+n)/m->cluster_size,&next);
        if (result || next!=last+1) break;
        size_t take=m->cluster_size;
        if (take>count-n) take=count-n;
        n+=take;
        last=next;
    }
    *disk=cluster_at(m,c)+in;
    *length=n;
    return result;
}

static int chain_bytes(struct fat_mount *m, struct fat_inode *i, uint64_t at,
    void *buffer, size_t count, int write, size_t *done)
{
    *done=0;
    while (*done<count) {
        uint64_t disk;
        size_t length;
        int mapping_error=chain_fragment(m,i,at,count-*done,&disk,&length);
        if (!length) return mapping_error;
        int r=bytes(m,disk,(uint8_t *)buffer+*done,length,write);
        if (r) return r;
        at+=length;
        *done+=length;
        /* A corrupt next link does not erase the already validated prefix. */
        if (mapping_error) return mapping_error;
    }
    return 0;
}
static int zero_range(struct fat_mount *m, struct fat_inode *i, uint64_t from, uint64_t end)
{
    while (from < end) {
        size_t n = end - from < m->zero_bytes ? end - from : m->zero_bytes, done;
        int r = chain_bytes(m, i, from, m->zeros, n, 1, &done);
        if (r) return r;
        from += done;
    }
    return 0;
}

struct fat_record {
    uint8_t raw[32], slots;
    uint64_t entry, first_slot, next;
    char name[766]; /* 255 UTF-16 units may occupy three UTF-8 bytes each. */
};
static const uint8_t lfn_offsets[13] = {1,3,5,7,9,14,16,18,20,22,24,28,30};
static unsigned upper(unsigned c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }
static int contains(const char *text, unsigned c)
{ while (*text) if ((unsigned char)*text++ == c) return 1; return 0; }
static int same_name(const char *a, const char *b, size_t n)
{
    if (strlen(a) != n) return 0;
    for (size_t j = 0; j < n; j++) if (upper((uint8_t)a[j]) != upper((uint8_t)b[j])) return 0;
    return 1;
}
static uint8_t short_checksum(const uint8_t *p)
{
    uint8_t sum = 0;
    for (unsigned j = 0; j < 11; j++) sum = ((sum & 1) << 7) + (sum >> 1) + p[j];
    return sum;
}
static int utf16_name(const uint16_t *u, size_t units, char *out)
{
    size_t n = 0;
    for (size_t j = 0; j < units && u[j] && u[j] != 0xffff; j++) {
        if (j >= 255) return -KERNEL_EILSEQ;
        uint32_t c = u[j];
        if (c >= 0xd800 && c <= 0xdbff) {
            if (j + 1 >= units || u[j + 1] < 0xdc00 || u[j + 1] > 0xdfff) return -KERNEL_EILSEQ;
            c = 0x10000 + ((c - 0xd800) << 10) + u[++j] - 0xdc00;
        } else if (c >= 0xdc00 && c <= 0xdfff) return -KERNEL_EILSEQ;
        if (c < 0x80) out[n++] = c;
        else if (c < 0x800) { out[n++] = 0xc0 | (c >> 6); out[n++] = 0x80 | (c & 63); }
        else if (c < 0x10000) {
            out[n++] = 0xe0 | (c >> 12); out[n++] = 0x80 | ((c >> 6) & 63); out[n++] = 0x80 | (c & 63);
        } else {
            out[n++] = 0xf0 | (c >> 18); out[n++] = 0x80 | ((c >> 12) & 63);
            out[n++] = 0x80 | ((c >> 6) & 63); out[n++] = 0x80 | (c & 63);
        }
    }
    out[n] = 0; return 0;
}
static int encode_name(const char *name, size_t n, uint16_t u[260], size_t *units)
{
    size_t count = 0;
    if (!n || name[n - 1] == ' ' || name[n - 1] == '.') return -KERNEL_EINVAL;
    for (size_t j = 0; j < n;) {
        uint32_t c = (uint8_t)name[j++], min = 0;
        unsigned more = 0;
        if (c >= 0xc2 && c <= 0xdf) { c &= 31; more = 1; min = 0x80; }
        else if (c >= 0xe0 && c <= 0xef) { c &= 15; more = 2; min = 0x800; }
        else if (c >= 0xf0 && c <= 0xf4) { c &= 7; more = 3; min = 0x10000; }
        else if (c >= 0x80) return -KERNEL_EILSEQ;
        if (more > n - j) return -KERNEL_EILSEQ;
        while (more--) {
            unsigned d = (uint8_t)name[j++];
            if ((d & 0xc0) != 0x80) return -KERNEL_EILSEQ;
            c = (c << 6) | (d & 63);
        }
        if (c < min || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) return -KERNEL_EILSEQ;
        if (c < 32 || c == 127 || (c < 128 && contains("\"*/:<>?\\|", c))) return -KERNEL_EINVAL;
        if (count + (c >= 0x10000 ? 2U : 1U) > 255) return -KERNEL_ENAMETOOLONG;
        if (c >= 0x10000) { c -= 0x10000; u[count++] = 0xd800 | (c >> 10); u[count++] = 0xdc00 | (c & 1023); }
        else u[count++] = c;
    }
    *units = count;
    while (count < 260) u[count++] = 0xffff;
    if (*units < 260) u[*units] = 0;
    return 0;
}
static void short_name(const uint8_t raw[32], char *name)
{
    size_t n = 0;
    for (unsigned j = 0; j < 8 && raw[j] != ' '; j++) {
        unsigned c = raw[j]; if (!j && c == 5) c = 0xe5;
        if ((raw[12] & 8) && c >= 'A' && c <= 'Z') c += 32;
        name[n++] = c;
    }
    if (raw[8] != ' ') name[n++] = '.';
    for (unsigned j = 8; j < 11 && raw[j] != ' '; j++) {
        unsigned c = raw[j]; if ((raw[12] & 16) && c >= 'A' && c <= 'Z') c += 32;
        name[n++] = c;
    }
    name[n] = 0;
}
static int directory_slot(struct fat_mount *m, struct fat_inode *dir, uint64_t slot, uint64_t *at)
{
    uint64_t offset = slot * 32;
    if (slot >= 65536) return -KERNEL_ENOSPC;
    int r = measure(m, dir); if (r) return r;
    if (offset >= (uint64_t)dir->clusters * m->cluster_size) return 0;
    uint32_t c; r = cluster_index(m, dir, offset / m->cluster_size, &c);
    if (r) return r;
    *at = cluster_at(m, c) + offset % m->cluster_size; return 1;
}
static int read_record(struct fat_mount *m, struct fat_inode *dir, uint64_t from, struct fat_record *out)
{
    uint16_t unicode[260]; unsigned expected = 0, total = 0; uint8_t checksum = 0;
    uint64_t first_slot = 0;
    for (uint64_t slot = from; slot < 65536; slot++) {
        uint64_t at; int r = directory_slot(m, dir, slot, &at);
        if (r <= 0) return r;
        uint8_t *p = out->raw;
        r = bytes(m, at, p, 32, 0); if (r) return r;
        if (!p[0]) return 0;
        if (p[0] == 0xe5) { expected = total = 0; continue; }
        if (p[11] == 15) {
            unsigned sequence = p[0] & 31;
            if ((p[0] & 0x40) && sequence && sequence <= 20) {
                total = expected = sequence; checksum = p[13]; first_slot = slot;
                memset(unicode, 0xff, sizeof(unicode));
            }
            if (!expected || sequence != expected || p[13] != checksum || p[12] || le16(p + 26)) {
                expected = total = 0; continue;
            }
            for (unsigned j = 0; j < 13; j++) unicode[(sequence - 1) * 13 + j] = le16(p + lfn_offsets[j]);
            expected--; continue;
        }
        if (p[11] & 8) { expected = total = 0; continue; }
        int long_name = total && !expected && short_checksum(p) == checksum;
        if (long_name && utf16_name(unicode, total * 13, out->name)) long_name = 0;
        if (!long_name) short_name(p, out->name);
        out->entry = at; out->next = slot + 1;
        out->first_slot = long_name ? first_slot : slot;
        out->slots = long_name ? total + 1 : 1;
        return 1;
    }
    return 0;
}
static int find_record(struct fat_mount *m, struct fat_inode *dir, const char *name, size_t length, struct fat_record *out)
{
    for (uint64_t pos = 0;; pos = out->next) {
        int r = read_record(m, dir, pos, out); if (r <= 0) return r ? r : -KERNEL_ENOENT;
        char alias[16]; short_name(out->raw, alias);
        if (same_name(out->name, name, length) || same_name(alias, name, length)) return 0;
    }
}
static struct fat_inode *inode_id(struct fat_mount *m, uint64_t id)
{
    struct fat_inode key = {.id = id}; return RB_FIND(fat_id_tree, &m->inodes, &key);
}
static int record_inode(struct fat_mount *m, uint64_t parent, const struct fat_record *record, struct fat_inode **out)
{
    struct fat_inode key = {.entry = record->entry};
    struct fat_inode *i = RB_FIND(fat_entry_tree, &m->entries, &key);
    if (!i) {
        if (m->next_id == UINT64_MAX) return -KERNEL_EOVERFLOW;
        int r = alloc(m, sizeof(*i), (void **)&i); if (r) return r;
        i->id = m->next_id++; i->parent = parent; i->entry = record->entry;
        i->first_slot = record->first_slot; i->slots = record->slots; i->linked = 1;
        i->first = ((uint32_t)le16(record->raw + 20) << 16) | le16(record->raw + 26);
        i->first &= 0x0fffffff; i->size = le32(record->raw + 28);
        i->direct_limit = i->size;
        i->attribute_read_only = !!(record->raw[11] & 1);
        i->mode = fat_mode(m, !!(record->raw[11] & 16), i->attribute_read_only);
        if (record->raw[11] & 16) i->size = 0;
        i->atime = from_dos(le16(record->raw + 18), 0);
        i->mtime = from_dos(le16(record->raw + 24), le16(record->raw + 22));
        i->ctime = from_dos(le16(record->raw + 16), le16(record->raw + 14));
        if (RB_INSERT(fat_id_tree, &m->inodes, i) || RB_INSERT(fat_entry_tree, &m->entries, i)) __builtin_trap();
    }
    *out = i; return 0;
}
static int child_inode(struct fat_mount *m, struct fat_inode *parent, const char *name, size_t n, struct fat_inode **out)
{
    if ((parent->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR) return -KERNEL_ENOTDIR;
    if (n == 1 && name[0] == '.') { *out = parent; return 0; }
    if (n == 2 && !memcmp(name, "..", 2)) { *out = inode_id(m, parent->parent); return *out ? 0 : -KERNEL_EUCLEAN; }
    struct fat_record record; int r = find_record(m, parent, name, n, &record);
    return r ? r : record_inode(m, parent->id, &record, out);
}
static int parent_path(struct fat_mount *m, const char *path, struct fat_inode **parent, const char **name, size_t *length)
{
    if (!path || *path != '/') return -KERNEL_EINVAL;
    struct fat_inode *i = inode_id(m, 1);
    while (*path == '/') path++;
    for (;;) {
        const char *end = path; while (*end && *end != '/') end++;
        size_t n = end - path;
        if (!n || n > 255) return n ? -KERNEL_ENAMETOOLONG : -KERNEL_EINVAL;
        const char *next = end; while (*next == '/') next++;
        if (!*next) { *parent = i; *name = path; *length = n; return 0; }
        int r = child_inode(m, i, path, n, &i); if (r) return r;
        path = next;
    }
}
static int resolve_path(struct fat_mount *m, const char *path, struct fat_inode **out)
{
    if (path && !strcmp(path, "/")) { *out = inode_id(m, 1); return 0; }
    struct fat_inode *parent; const char *name; size_t n;
    int r = parent_path(m, path, &parent, &name, &n);
    return r ? r : child_inode(m, parent, name, n, out);
}
static int leap(unsigned y) { return !(y % 4) && (y % 100 || !(y % 400)); }
static const uint8_t month_days[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
static uint32_t dos_time(struct kernel_vfs_timespec time)
{
    uint64_t seconds = time.seconds > 315532800 ? time.seconds - 315532800 : 0;
    unsigned days = seconds / 86400, year = 1980, month = 0;
    while (year < 2107 && days >= 365U + leap(year)) { days -= 365U + leap(year); year++; }
    while (month < 11 && days >= (unsigned)month_days[month] + (month == 1 && leap(year))) {
        days -= month_days[month] + (month == 1 && leap(year)); month++;
    }
    uint16_t date = ((year - 1980) << 9) | ((month + 1) << 5) | (days + 1);
    uint16_t clock = ((seconds / 3600 % 24) << 11) | ((seconds / 60 % 60) << 5) | (seconds % 60 / 2);
    return (uint32_t)date << 16 | clock;
}
static struct kernel_vfs_timespec from_dos(uint16_t date, uint16_t clock)
{
    unsigned y = 1980 + (date >> 9), mo = (date >> 5) & 15, d = date & 31;
    if (!mo || mo > 12 || !d || d > (unsigned)month_days[mo - 1] + (mo == 2 && leap(y)) ||
        (clock >> 11) > 23 || ((clock >> 5) & 63) > 59 || (clock & 31) > 29)
        return (struct kernel_vfs_timespec){0};
    uint64_t days = 3652;
    for (unsigned j = 1980; j < y; j++) days += 365 + leap(j);
    for (unsigned j = 1; j < mo; j++) days += month_days[j - 1] + (j == 2 && leap(y));
    days += d - 1;
    return (struct kernel_vfs_timespec){days * 86400 + (clock >> 11) * 3600 + ((clock >> 5) & 63) * 60 + (clock & 31) * 2, 0};
}
static void entry_times(uint8_t raw[32], struct fat_inode *i)
{
    uint32_t c = dos_time(i->ctime), a = dos_time(i->atime), t = dos_time(i->mtime);
    put32(raw + 14, c); put16(raw + 18, a >> 16); put32(raw + 22, t);
}
static int store_inode(struct fat_mount *m, struct fat_inode *i)
{
    if (!i->linked || i->id == 1) { i->times_dirty = 0; return 0; }
    uint8_t raw[32]; int r = bytes(m, i->entry, raw, 32, 0); if (r) return r;
    if (!raw[0] || raw[0] == 0xe5 || raw[11] == 15) return fail(m, -KERNEL_EUCLEAN);
    put16(raw + 20, i->first >> 16); put16(raw + 26, i->first);
    put32(raw + 28, (i->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR ? 0 : i->size);
    raw[11] = (raw[11] & ~1U) | i->attribute_read_only;
    entry_times(raw, i);
    r = bytes(m, i->entry, raw, 32, 1);
    if (!r) i->times_dirty = 0;
    return r;
}
static int free_slots(struct fat_mount *m, struct fat_inode *dir, unsigned count, uint64_t *first, int *past_end)
{
    unsigned run = 0; uint64_t start = 0; int end = 0;
    for (uint64_t slot = 0; slot < 65536; slot++) {
        uint64_t at; int r = directory_slot(m, dir, slot, &at);
        if (r < 0 && r != -KERNEL_ENOSPC) return r;
        if (r <= 0) {
            r = grow_chain(m, dir, slot * 32 / m->cluster_size + 1);
            if (r) return r;
            end = 1;
        }
        uint8_t tag = 0;
        if (!end) { r = bytes(m, at, &tag, 1, 0); if (r) return r; }
        if (!tag) end = 1;
        if (end || tag == 0xe5) {
            if (!run) start = slot;
            if (++run == count) { *first = start; *past_end = end; return 0; }
        } else run = 0;
    }
    return -KERNEL_ENOSPC;
}
static int short_exists(struct fat_mount *m, struct fat_inode *dir, const uint8_t name[11])
{
    struct fat_record record;
    for (uint64_t pos = 0;; pos = record.next) {
        int r = read_record(m, dir, pos, &record); if (r <= 0) return r;
        if (!memcmp(record.raw, name, 11)) return 1;
    }
}
static int short_character(unsigned c)
{ return c >= 33 && c < 127 && !contains("\"*+,./:;<=>?[\\]|", c); }
static int make_short(struct fat_mount *m, struct fat_inode *dir, const char *name, size_t n, uint8_t out[11])
{
    const char *dot = 0;
    for (size_t j = 0; j < n; j++) if (name[j] == '.') dot = name + j;
    size_t base = dot ? (size_t)(dot - name) : n, ext = dot ? n - base - 1 : 0;
    int direct = base && base <= 8 && ext <= 3;
    memset(out, ' ', 11);
    for (size_t j = 0; j < n; j++) if ((name + j != dot && !short_character((uint8_t)name[j])) ||
        ((uint8_t)name[j] >= 'a' && (uint8_t)name[j] <= 'z')) direct = 0;
    if (direct) {
        memcpy(out, name, base); if (ext) memcpy(out + 8, dot + 1, ext);
        int r = short_exists(m, dir, out); if (r <= 0) return r;
    }
    uint8_t stem[8]; size_t stem_n = 0;
    for (size_t j = 0; j < base && stem_n < 8; j++) {
        unsigned c = (uint8_t)name[j];
        if (c == ' ' || c == '.') continue;
        stem[stem_n++] = short_character(c) ? upper(c) : '_';
    }
    if (!stem_n) stem[stem_n++] = '_';
    for (unsigned serial = 1; serial < 1000000; serial++) {
        char digits[6]; unsigned d = 0, v = serial;
        do { digits[d++] = '0' + v % 10; v /= 10; } while (v);
        memset(out, ' ', 11);
        size_t prefix = stem_n < 7 - d ? stem_n : 7 - d;
        memcpy(out, stem, prefix); out[prefix++] = '~';
        while (d) out[prefix++] = digits[--d];
        for (size_t j = 0; j < ext && j < 3; j++) {
            unsigned c = (uint8_t)dot[j + 1]; out[8 + j] = short_character(c) ? upper(c) : '_';
        }
        int r = short_exists(m, dir, out); if (r <= 0) return r;
    }
    return -KERNEL_ENOSPC;
}
static int write_slot(struct fat_mount *m, struct fat_inode *dir, uint64_t slot, uint8_t raw[32])
{
    uint64_t at; int r = directory_slot(m, dir, slot, &at);
    return r < 0 ? r : !r ? fail(m, -KERNEL_EUCLEAN) : bytes(m, at, raw, 32, 1);
}
static int erase_slots(struct fat_mount *m, struct fat_inode *dir, uint64_t slot, unsigned count)
{
    /* Remove the short entry first. Its preceding LFN fragments alone never
     * name a file if a subsequent media operation fails. */
    while (count) {
        uint64_t at; int r = directory_slot(m, dir, slot + --count, &at);
        if (r <= 0) return r ? r : fail(m, -KERNEL_EUCLEAN);
        uint8_t deleted = 0xe5; r = bytes(m, at, &deleted, 1, 1); if (r) return r;
    }
    return 0;
}
static int add_entry(struct fat_mount *m, struct fat_inode *dir, const char *name, size_t n,
    const uint8_t original[32], struct fat_record *record)
{
    uint16_t unicode[260]; size_t units;
    int r = encode_name(name, n, unicode, &units); if (r) return r;
    uint8_t alias[11]; r = make_short(m, dir, name, n, alias); if (r) return r;
    uint8_t raw[32]; memcpy(raw, original, 32); memcpy(raw, alias, 11); raw[12] = 0;
    char short_text[16]; short_name(raw, short_text);
    unsigned long_slots = strlen(short_text) == n && !memcmp(short_text, name, n) ? 0 : (units + 12) / 13;
    uint64_t start = 0; int past_end = 0;
    r = free_slots(m, dir, long_slots + 1, &start, &past_end); if (r) return r;
    if (past_end && start + long_slots + 1 < 65536) {
        uint64_t at; r = directory_slot(m, dir, start + long_slots + 1, &at);
        if (r < 0) return r;
        if (r) {
            uint8_t end = 0;
            /* Bytes beyond the old terminator can contain deleted history.
             * Move the terminator before publishing the new directory entry. */
            r = bytes(m, at, &end, 1, 1); if (r) return r;
        }
    }
    uint8_t checksum = short_checksum(alias);
    for (unsigned j = long_slots; j; j--) {
        uint8_t fragment[32]; memset(fragment, 0xff, 32);
        fragment[0] = j | (j == long_slots ? 0x40 : 0); fragment[11] = 15;
        fragment[12] = 0; fragment[13] = checksum; put16(fragment + 26, 0);
        for (unsigned k = 0; k < 13; k++) put16(fragment + lfn_offsets[k], unicode[(j - 1) * 13 + k]);
        r = write_slot(m, dir, start + long_slots - j, fragment); if (r) return r;
    }
    r = write_slot(m, dir, start + long_slots, raw); if (r) return r;
    uint64_t at; r = directory_slot(m, dir, start + long_slots, &at);
    if (r <= 0) return r ? r : fail(m, -KERNEL_EUCLEAN);
    *record = (struct fat_record){.entry = at, .first_slot = start, .slots = long_slots + 1, .next = start + long_slots + 1};
    memcpy(record->raw, raw, 32); memcpy(record->name, name, n); record->name[n] = 0;
    dir->mtime = dir->ctime = now(); return store_inode(m, dir);
}
static int fat_error(struct kernel_vfs_instance *instance)
{ return __atomic_load_n(&fm(instance)->error, __ATOMIC_ACQUIRE); }
static int root(struct kernel_vfs_instance *instance, uint64_t *id, uint32_t *mode)
{
    struct fat_mount *m = fm(instance); *id = 1; *mode = inode_id(m, 1)->mode; return fat_error(instance);
}
static int lookup(struct kernel_vfs_instance *instance, uint64_t parent, const char *name, size_t n,
    uint64_t *id, uint32_t *mode)
{
    struct fat_mount *m = fm(instance);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    int r = fat_error(instance); if (r) return r;
    struct fat_inode *p = inode_id(m, parent), *i;
    if (!p || !p->linked) return -KERNEL_ENOENT;
    r = child_inode(m, p, name, n, &i);
    if (!r) { *id = i->id; *mode = i->mode; }
    return r;
}
static int entry_name(struct kernel_vfs_instance *instance, uint64_t id, char *name, size_t capacity)
{
    struct fat_mount *m = fm(instance);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    struct fat_inode *i = inode_id(m, id);
    if (!i || !i->linked) return -KERNEL_ENOENT;
    struct fat_inode *parent = inode_id(m, i->parent);
    if (!parent) return fail(m, -KERNEL_EUCLEAN);
    struct fat_record record; int r = read_record(m, parent, i->first_slot, &record);
    if (r < 0) return r;
    if (!r || record.entry != i->entry) return fail(m, -KERNEL_EUCLEAN);
    size_t n = strlen(record.name); if (n >= capacity) return -KERNEL_ENAMETOOLONG;
    memcpy(name, record.name, n + 1); return 0;
}
static int open_inode(struct kernel_vfs_mount *mount, const char *path, uint64_t id,
    uint32_t mode, struct kernel_vfs_file *file)
{
    (void)mode;
    struct fat_mount *m = fm(mount->private_data); struct fat_inode *i = 0;
    struct kernel_vfs_node *node = 0;
    {
        KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
        int r = fat_error(&m->instance); if (r) return r;
        if (id) i = inode_id(m, id);
        else { r = resolve_path(m, path, &i); if (r) return r; }
        if (!i || !i->linked) return -KERNEL_ENOENT;
        r = alloc(m, sizeof(*node), (void **)&node); if (r) return r;
        node->inode = i->id; node->mode = i->mode; node->size = i->size;
        node->uid = m->options.uid;
        node->gid = m->options.gid;
        node->max_size = UINT32_MAX; node->backend_data = i;
        __atomic_add_fetch(&i->handles, 1, __ATOMIC_RELAXED);
    }
    return kernel_vfs_publish_node(mount, node, file, 0);
}

static void handle_filesystem(struct kernel_vfs_instance *instance, unsigned char identity[16])
{
    const struct fat_mount *mount = fm(instance);
    const uint64_t values[2] = {instance->backend_mount.id, mount->handle_epoch};
    memcpy(identity, values, sizeof(values));
}

static uint32_t handle_generation(struct kernel_vfs_node *node)
{
    (void)node;
    /* Inode numbers are monotonic within one mounted FAT instance. */
    return 0;
}

static int handle_open(struct kernel_vfs_mount *mount, const struct kernel_vfs_handle *handle,
    struct kernel_vfs_file *file)
{
    if (handle->generation) return -KERNEL_ESTALE;
    return open_inode(mount, NULL, handle->inode, 0, file);
}

static const struct kernel_vfs_export_ops fat_export = {
    .type = KERNEL_VFS_HANDLE_FAT32,
    .filesystem = handle_filesystem,
    .generation = handle_generation,
    .open = handle_open,
};

static int close_node(struct kernel_vfs_node *node)
{
    struct fat_inode *i = fi(node);
    unsigned handles = __atomic_fetch_sub(&i->handles, 1, __ATOMIC_ACQ_REL);
    if (!handles) __builtin_trap();
    if (handles == 1 && !__atomic_load_n(&i->linked, __ATOMIC_ACQUIRE))
        retire_inode(fm(node->instance), i);
    return 0;
}
static int create_child(struct fat_mount *m, uint64_t parent_inode, const char *path, uint32_t mode, struct fat_inode **out)
{
    if (m->instance.read_only) return -KERNEL_EROFS;
    collect_retired(m);
    struct fat_inode *parent; const char *name; size_t n;
    parent = inode_id(m, parent_inode);
    if (!parent || !parent->linked) return -KERNEL_ENOENT;
    name = path; n = strlen(name);
    int r;
    struct fat_record record;
    r = find_record(m, parent, name, n, &record);
    if (r != -KERNEL_ENOENT) return r ? r : -KERNEL_EEXIST;
    int directory = (mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR;
    struct fat_inode fresh = {.mode = mode, .linked = 1, .measured = 1};
    fresh.atime = fresh.mtime = fresh.ctime = now();
    if (directory) {
        r = grow_chain(m, &fresh, 1); if (r) return r;
        uint8_t dot[32] = {0}; memcpy(dot, ".          ", 11); dot[11] = 16;
        put16(dot + 20, fresh.first >> 16); put16(dot + 26, fresh.first); entry_times(dot, &fresh);
        r = bytes(m, cluster_at(m, fresh.first), dot, 32, 1);
        uint32_t p = parent->id == 1 ? 0 : parent->first;
        memcpy(dot, "..         ", 11); put16(dot + 20, p >> 16); put16(dot + 26, p);
        if (!r) r = bytes(m, cluster_at(m, fresh.first) + 32, dot, 32, 1);
        if (r) return r;
    }
    uint8_t raw[32] = {0}; raw[11] = directory ? 16 : 32;
    put16(raw + 20, fresh.first >> 16); put16(raw + 26, fresh.first); entry_times(raw, &fresh);
    r = add_entry(m, parent, name, n, raw, &record);
    if (r) { if (!m->error && fresh.first) (void)free_chain(m, fresh.first); return r; }
    struct fat_inode *i; r = record_inode(m, parent->id, &record, &i);
    if (r) {
        int cleanup = erase_slots(m, parent, record.first_slot, record.slots);
        if (!cleanup && fresh.first) cleanup = free_chain(m, fresh.first);
        return cleanup ? cleanup : r;
    }
    if (out) *out = i;
    return 0;
}
static int create(struct kernel_vfs_mount *mount, struct kernel_vfs_node *parent, const char *path, uint32_t mode, struct kernel_vfs_file *file,uint32_t umask)
{
    mode &= ~umask;
    if ((mode & KERNEL_VFS_S_IFMT) && (mode & KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG)
        return -KERNEL_ENOTSUP;
    struct fat_mount *m = fm(mount->private_data); uint64_t id;
    {
        KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
        int r = fat_error(&m->instance); if (r) return r;
        struct fat_inode *i; r = create_child(m, parent->inode, path, KERNEL_VFS_S_IFREG | (mode & 0777), &i);
        if (r) return r;
        id = i->id;
    }
    return open_inode(mount, 0, id, 0, file);
}
static int create_named(struct fat_mount *m, uint64_t parent, const char *name,
    uint32_t mode, struct kernel_vfs_handle *handle)
{
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    int r = fat_error(&m->instance);
    if (r) return r;
    struct fat_inode *created;
    r = create_child(m, parent, name, mode, handle ? &created : NULL);
    if (!r && handle) {
        *handle = (struct kernel_vfs_handle){.inode = created->id};
        handle_filesystem(&m->instance, handle->filesystem);
    }
    return r;
}

static int mkdir_inode(struct kernel_vfs_mount *mount, uint64_t parent, const char *name,
    uint32_t mode, uint32_t umask)
{
    return create_named(fm(mount->private_data), parent, name,
        KERNEL_VFS_S_IFDIR | (mode & ~umask & 0777U), NULL);
}

static int mknod_inode(struct kernel_vfs_instance *instance, uint64_t parent, const char *name,
    uint32_t type, uint32_t mode, uint32_t device, uint32_t umask)
{
    (void)device;
    if (type != KERNEL_VFS_S_IFREG) return -KERNEL_EOPNOTSUPP;
    return create_named(fm(instance), parent, name, type | (mode & ~umask & 0777U), NULL);
}

static int create_with_handle(struct kernel_vfs_mount *mount, uint64_t parent, const char *name,
    uint32_t mode, uint32_t device, const char *target, uint32_t umask,
    struct kernel_vfs_handle *handle)
{
    (void)device;
    (void)target;
    uint32_t type = mode & KERNEL_VFS_S_IFMT;
    if (type != KERNEL_VFS_S_IFDIR && type != KERNEL_VFS_S_IFREG) return -KERNEL_EOPNOTSUPP;
    return create_named(fm(mount->private_data), parent, name, type | (mode & ~umask & 0777U), handle);
}
static int empty_directory(struct fat_mount *m, struct fat_inode *i)
{
    struct fat_record record;
    for (uint64_t pos = 0;; pos = record.next) {
        int r = read_record(m, i, pos, &record); if (r <= 0) return r ? r : 1;
        if (strcmp(record.name, ".") && strcmp(record.name, "..")) return 0;
    }
}
static void unlink_identity(struct fat_mount *m, struct fat_inode *i)
{
    if (!i->linked || RB_REMOVE(fat_entry_tree, &m->entries, i) != i) __builtin_trap();
    __atomic_store_n(&i->linked, 0, __ATOMIC_RELEASE);
    uintptr_t irq = arch_interrupt_save();
    KERNEL_TASK_LOCK_SCOPE(vfs_state, &kernel_vfs_state_lock);
    struct kernel_vfs_node *node = kernel_vfs_node_find(&m->instance, i->id);
    if (node) node->unlinked = 1;
    arch_interrupt_restore(irq);
}
static int remove_path(struct kernel_vfs_mount *mount, uint64_t parent_inode, const char *path, int directory)
{
    struct fat_mount *m = fm(mount->private_data);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    int r = fat_error(&m->instance); if (r) return r;
    struct fat_inode *parent, *i; const char *name; size_t n;
    parent = inode_id(m, parent_inode);
    if (!parent || !parent->linked) return -KERNEL_ENOENT;
    name = path; n = strlen(name);
    r = child_inode(m, parent, name, n, &i); if (r) return r;
    int isdir = (i->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR;
    if (directory != isdir) return directory ? -KERNEL_ENOTDIR : -KERNEL_EISDIR;
    if (isdir) { r = empty_directory(m, i); if (r <= 0) return r ? r : -KERNEL_ENOTEMPTY; }
    r = erase_slots(m, parent, i->first_slot, i->slots); if (r) return r;
    unlink_identity(m, i); parent->mtime = parent->ctime = i->ctime = now();
    /* No node exists for a name that has only been looked up. Otherwise the
     * common VFS closes writeback and mapping users before releasing content. */
    if (!__atomic_load_n(&i->handles, __ATOMIC_ACQUIRE)) {
        r = trim_chain(m, i, 0); i->size = 0;
        if (!r) retire_inode(m, i);
    }
    return r ? r : store_inode(m, parent);
}
static int unlink_file(struct kernel_vfs_mount *m, uint64_t parent_inode, const char *p) { return remove_path(m, parent_inode, p, 0); }
static int rmdir_inode(struct kernel_vfs_mount *m, uint64_t parent_inode, const char *p) { return remove_path(m, parent_inode, p, 1); }
static void release_unlinked(struct kernel_vfs_node *node)
{
    KERNEL_LOCK_SCOPE(io); kernel_vfs_node_lock(node, &io, 1);
    if (!node->unlinked || node->retired || node->open_files || node->exec_users) return;
    struct fat_mount *m = fm(node->instance);
    enum kernel_page_cache_status status = kernel_page_cache_invalidate_node(node->instance->page_cache, node);
    if (status != KERNEL_PAGE_CACHE_STATUS_OK) return;
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    int r = fat_error(node->instance);
    if (!r) r = trim_chain(m, fi(node), 0);
    if (r) kernel_vfs_record_writeback_error(node, r);
    else { fi(node)->size = 0; node->retired = 1; }
}
static int rename_inode(struct kernel_vfs_instance *instance, uint64_t old_parent, const char *old_name,
    uint64_t new_parent, const char *new_name, unsigned flags, struct kernel_vfs_rename_result *result)
{
    struct fat_mount *m = fm(instance);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    int r = fat_error(instance); if (r) return r;
    struct fat_inode *op = inode_id(m, old_parent), *np = inode_id(m, new_parent), *i, *dest = 0;
    if (!op || !np) return -KERNEL_ENOENT;
    r = child_inode(m, op, old_name, strlen(old_name), &i); if (r) return r;
    r = child_inode(m, np, new_name, strlen(new_name), &dest);
    if (r && r != -KERNEL_ENOENT) return r;
    if (dest && (flags & 1)) return -KERNEL_EEXIST;
    if (dest == i) {
        if (!strcmp(old_name, new_name) && op == np) return 0;
        /* A case-only rename must still replace the on-disk spelling. */
        dest = 0;
    }
    int directory = (i->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR;
    if (dest) {
        int dd = (dest->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR;
        if (dd != directory) return directory ? -KERNEL_ENOTDIR : -KERNEL_EISDIR;
        if (dd) { r = empty_directory(m, dest); if (r <= 0) return r ? r : -KERNEL_ENOTEMPTY; }
    }
    if (directory) for (struct fat_inode *p = np;; p = inode_id(m, p->parent)) {
        if (!p) return fail(m, -KERNEL_EUCLEAN);
        if (p == i) return -KERNEL_EINVAL;
        if (p->id == 1) break;
    }
    uint8_t raw[32]; r = bytes(m, i->entry, raw, 32, 0); if (r) return r;
    struct fat_record replacement;
    /* Reserve the complete destination before altering either existing name.
     * FAT has no journal; media failures retain the mount and its dirty flag. */
    r = add_entry(m, np, new_name, strlen(new_name), raw, &replacement); if (r) return r;
    if (directory && op != np) {
        uint8_t dotdot[32]; size_t done;
        r = chain_bytes(m, i, 32, dotdot, 32, 0, &done);
        if (!r && memcmp(dotdot, "..         ", 11)) r = fail(m, -KERNEL_EUCLEAN);
        uint32_t p = np->id == 1 ? 0 : np->first;
        if (!r) {
            put16(dotdot + 20, p >> 16); put16(dotdot + 26, p);
            r = chain_bytes(m, i, 32, dotdot, 32, 1, &done);
        }
        if (r) return r;
    }
    if (dest) {
        r = erase_slots(m, np, dest->first_slot, dest->slots); if (r) return r;
        result->replaced_inode = dest->id; result->replaced_last_link = 1;
        unlink_identity(m, dest);
        if (!__atomic_load_n(&dest->handles, __ATOMIC_ACQUIRE)) {
            r = trim_chain(m, dest, 0); if (r) return r;
            dest->size = 0;
            retire_inode(m, dest);
        }
    }
    r = erase_slots(m, op, i->first_slot, i->slots); if (r) return r;
    if (RB_REMOVE(fat_entry_tree, &m->entries, i) != i) __builtin_trap();
    i->entry = replacement.entry; i->first_slot = replacement.first_slot; i->slots = replacement.slots;
    i->parent = new_parent; i->ctime = op->mtime = op->ctime = np->mtime = np->ctime = now();
    if (RB_INSERT(fat_entry_tree, &m->entries, i)) __builtin_trap();
    result->changed = 1;
    r = store_inode(m, i);
    if (!r) r = store_inode(m, op);
    if (!r && np != op) r = store_inode(m, np);
    return r;
}
static int dir_entry(struct kernel_vfs_file *file, uint64_t pos, uint64_t *next, uint64_t *id,
    uint8_t *type, char *name, size_t capacity)
{
    struct kernel_vfs_node *node = file->private_data;
    struct fat_mount *m = fm(node->instance); struct fat_inode *dir = fi(node);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    int r = fat_error(node->instance); if (r) return r;
    if ((dir->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR) return -KERNEL_ENOTDIR;
    if (pos < 2) {
        if (capacity < 3) return -KERNEL_ENAMETOOLONG;
        strcpy(name, pos ? ".." : "."); *next = pos + 1; *id = pos ? dir->parent : dir->id; *type = 4; return 1;
    }
    struct fat_record record;
    for (uint64_t slot = pos - 2;; slot = record.next) {
        r = read_record(m, dir, slot, &record); if (r <= 0) return r;
        if (!strcmp(record.name, ".") || !strcmp(record.name, "..")) continue;
        struct fat_inode *i; r = record_inode(m, dir->id, &record, &i); if (r) return r;
        size_t n = strlen(record.name); if (n >= capacity) return -KERNEL_ENAMETOOLONG;
        memcpy(name, record.name, n + 1); *next = record.next + 2; *id = i->id;
        *type = (i->mode & KERNEL_VFS_S_IFMT) >> 12; return 1;
    }
}
static int fat_bmap(struct kernel_vfs_node *node,uint32_t index,uint64_t *block)
{
    struct fat_mount *m=fm(node->instance);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata,&g);
    uint64_t disk;
    size_t length;
    int error=chain_fragment(m,fi(node),(uint64_t)index*m->sector_size,m->sector_size,&disk,&length);
    if(!error)*block=disk/m->sector_size;
    return error;
}

static int fat_swap_map(struct kernel_vfs_node *node,uint64_t *offsets,uint32_t pages)
{
    struct fat_mount *m=fm(node->instance);
    for(unsigned i=0;i<pages;) {
        uint64_t disk;
        size_t length;
        KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata,&g);
        int error=chain_fragment(m,fi(node),(uint64_t)i*BOAROS_PAGE_SIZE,
            (size_t)(pages-i)*BOAROS_PAGE_SIZE,&disk,&length);
        if(error)return error;
        if(length%BOAROS_PAGE_SIZE || !length)return -KERNEL_EINVAL;
        for(size_t j=0;j<length;j+=BOAROS_PAGE_SIZE)offsets[i++]=disk+j;
    }
    return 0;
}

static size_t direct_alignment(struct kernel_vfs_node *node)
{ return fm(node->instance)->sector_size; }
static uint64_t direct_write_limit(struct kernel_vfs_node *node)
{
    struct fat_mount *m=fm(node->instance);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata,&g);
    return fi(node)->direct_limit;
}
static int pread_inode(struct kernel_vfs_node *node, uint64_t offset, void *buffer, size_t size, size_t *read)
{
    struct fat_mount *m = fm(node->instance); struct fat_inode *i = fi(node); *read = 0;
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    int r = fat_error(node->instance); if (r) return r;
    uint64_t length=kernel_vfs_node_size(node);
    if (offset>=length) return 0;
    if (size>length-offset) size=length-offset;
    return chain_bytes(m, i, offset, buffer, size, 0, read);
}
static int reserve_write(struct kernel_vfs_node *node,uint64_t offset,size_t size,
    size_t *ready,int *complete,struct file_write_reservation *ticket)
{
    struct fat_mount *m = fm(node->instance); struct fat_inode *i = fi(node);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    *ready = 0; *complete = 0;
    int r = fat_error(node->instance); if (r) return r;
    if (offset > UINT32_MAX || size > UINT32_MAX - offset) return -KERNEL_EFBIG;
    uint64_t end = offset + size, before = node->size;
    if (!size) return 0;
    r = measure(m, i); if (r) return r;
    if (end>before) ticket->owner=i;
    uint32_t first=i->first;
    r = grow_chain(m, i, (end + m->cluster_size - 1) / m->cluster_size);
    if (r && r != -KERNEL_ENOSPC) return r;
    uint64_t available = (uint64_t)i->clusters * m->cluster_size;
    if (available > end) available = end;
    if (offset < available) *ready = available - offset;
    if (offset > before && available > before) {
        int zero = zero_range(m, i, before, offset < available ? offset : available);
        if (zero) { *ready = 0; return zero; }
    }
    if (*ready && offset + *ready > i->direct_limit)
        i->direct_limit = (offset + *ready + m->sector_size - 1) & ~((uint64_t)m->sector_size - 1);
    int stored = first==i->first?0:store_inode(m,i);
    return stored ? stored : r;
}
static int writeback(struct kernel_vfs_node *node, struct file_write_span *spans, size_t count,
    struct file_writeback_wait *wait)
{
    (void)wait;
    struct fat_mount *m = fm(node->instance); struct fat_inode *i = fi(node);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    int r = fat_error(node->instance);
    for (size_t j = 0; j < count; j++) spans[j].written = 0;
    for (size_t first=0;!r && first<count;) {
        struct kernel_block_span batch[8];
        unsigned n=0;
        while (n<sizeof(batch)/sizeof(batch[0]) && first+n<count) {
            const struct file_write_span *span=&spans[first+n];
            uint64_t offset;
            size_t length;
            if (!span->size || span->offset>UINT32_MAX || span->size>UINT32_MAX-span->offset ||
                ((span->offset|span->size)&(m->sector_size-1)) ||
                chain_fragment(m,i,span->offset,span->size,&offset,&length) || length!=span->size)
                break;
            batch[n++]=(struct kernel_block_span){offset,span->buffer,length};
        }
        if (n>1) {
            for (unsigned j=0;j<n;j++)
                if (m->sector_at>=batch[j].offset && m->sector_at-batch[j].offset<batch[j].size)
                    m->sector_at=UINT64_MAX;
            r=fail(m,block_error(kernel_block_write_batch(m->block,batch,n)));
            if (!r) {
                m->pending_flush=true;
                for (unsigned j=0;j<n;j++) spans[first+j].written=batch[j].size;
            }
        } else {
            struct file_write_span *span=&spans[first];
            if (span->offset>UINT32_MAX || span->size>UINT32_MAX-span->offset) return -KERNEL_EFBIG;
            if (n) {
                r=bytes(m,batch[0].offset,(void *)span->buffer,batch[0].size,1);
                if (!r) span->written=span->size;
            } else r=chain_bytes(m,i,span->offset,(void *)span->buffer,span->size,1,&span->written);
            n=1;
        }
        for (unsigned j=0;j<n;j++) {
            const struct file_write_span *span=&spans[first+j];
            if (span->written && span->offset+span->written>i->size)
                i->size=span->offset+span->written;
        }
        first+=n;
    }
    if (!r) r = store_inode(m, i);
    return r;
}
static void finish_reservation(struct kernel_vfs_node *node,struct file_write_reservation *ticket,
    uint64_t start,uint64_t end)
{
    (void)start;(void)end;
    struct fat_mount *m = fm(node->instance); struct fat_inode *i = fi(node);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    ticket->owner=NULL;
    if (fat_error(node->instance)) return;
    uint64_t size=kernel_vfs_node_size(node);
    uint64_t direct_limit=(size+m->sector_size-1)&~((uint64_t)m->sector_size-1);
    if (i->direct_limit>direct_limit) i->direct_limit=direct_limit;
    uint32_t keep=(size+m->cluster_size-1)/m->cluster_size;
    if (keep>=i->clusters) return;
    if (!keep) {
        uint32_t first=i->first;
        i->first=0;
        int error=store_inode(m,i);
        i->first=first;
        if (error) { fail(m,-KERNEL_EIO);return; }
    }
    /* Accepted bytes still belong to the dirty cache. The writeback path
     * advances the directory entry's length after writing their data. */
    if (trim_chain(m,i,keep)) fail(m,-KERNEL_EIO);
}
static int truncate_inode(struct kernel_vfs_node *node, uint64_t size, uint64_t *actual, int *changed)
{
    struct fat_mount *m = fm(node->instance); struct fat_inode *i = fi(node);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    *actual = kernel_vfs_node_size(node); *changed = 0;
    int r = fat_error(node->instance); if (r) return r;
    if (size > UINT32_MAX) return -KERNEL_EFBIG;
    uint32_t old = *actual, disk_size=i->size, needed = (size + m->cluster_size - 1) / m->cluster_size;
    r = measure(m, i); if (r) return r;
    uint32_t previous_clusters = i->clusters;
    r = grow_chain(m, i, needed);
    if (r) {
        if (r == -KERNEL_ENOSPC) {
            int rollback = trim_chain(m, i, previous_clusters);
            if (rollback) return rollback;
        }
        return r;
    }
    /* Allocation initializes every new cluster before linking it. Only the
     * range between the old EOF and the end of the old chain may need zeroing. */
    uint64_t old_chain_end = (uint64_t)previous_clusters * m->cluster_size;
    if (size > old && old < old_chain_end) {
        r = zero_range(m, i, old, size < old_chain_end ? size : old_chain_end);
        if (r) return r;
    }
    if (size < old && size % m->cluster_size) {
        r = zero_range(m, i, size, (size / m->cluster_size + 1) * m->cluster_size); if (r) return r;
    }
    i->size = size>old || size<disk_size ? size : disk_size;
    i->mtime = i->ctime = now();
    /* Publish the smaller EOF before releasing clusters. On an error the VFS
     * must retain this committed size and invalidate the same cache suffix. */
    uint32_t first = i->first;
    if (!size) i->first = 0;
    r = store_inode(m, i);
    if (r) { i->first = first; i->size = disk_size; return r; }
    *actual = size; *changed = 1; i->direct_limit = size;
    i->first = first;
    return trim_chain(m, i, needed);
}
static struct kernel_block_device *block_device(struct kernel_vfs_instance *instance)
{ return fm(instance)->block; }
static int writeback_allowed(struct kernel_vfs_instance *instance)
{
    (void)instance;
    /* A latched media error is a writeback result, not temporary lock
     * contention. Let the backend report that errno to the sync caller. */
    return 1;
}
static int stat_inode(const struct kernel_vfs_file *file, struct kernel_vfs_stat *stat)
{
    struct kernel_vfs_node *node = file->private_data;
    struct fat_mount *m = fm(node->instance); struct fat_inode *i = fi(node);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    int r = fat_error(node->instance); if (r) return r;
    r = measure(m, i); if (r) return r;
    uint64_t size = (i->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR ? (uint64_t)i->clusters * m->cluster_size : node->size;
    *stat = (struct kernel_vfs_stat){.dev = m->instance.device_id, .ino = i->id, .mode = i->mode,
        .uid = m->options.uid, .gid = m->options.gid,
        .nlink = i->linked ? ((i->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR ? 2 : 1) : 0,
        .size = size, .blocks = (uint64_t)i->clusters * m->cluster_size / 512,
        .blksize = m->cluster_size, .atime = i->atime, .mtime = i->mtime, .ctime = i->ctime};
    return 0;
}
static int statfs(struct kernel_vfs_mount *mount, struct kernel_vfs_statfs *stat)
{
    struct fat_mount *m = fm(mount->private_data);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    *stat = (struct kernel_vfs_statfs){.type = 0x4d44, .block_size = m->cluster_size,
        .blocks = m->cluster_count, .free_blocks = m->free_clusters, .available_blocks = m->free_clusters,
        /* VFAT statfs reports FAT_LFN_LEN times Linux's worst-case charset width. */
        .fsid = mount->id, .name_length = 255U * 6U, .flags = m->instance.read_only ? 1 : 0};
    return fat_error(&m->instance);
}
static int time_not_after(struct kernel_vfs_timespec a, struct kernel_vfs_timespec b)
{ return a.seconds < b.seconds || (a.seconds == b.seconds && a.nanoseconds <= b.nanoseconds); }
static int access_time_needed(const struct fat_inode *i, struct kernel_vfs_timespec time,unsigned policy)
{
    return (policy&VFS_ATIME_STRICT) || time_not_after(i->atime, i->mtime) || time_not_after(i->atime, i->ctime) ||
        (time.seconds >= i->atime.seconds && (uint64_t)time.seconds - i->atime.seconds >= 86400);
}
static void accessed(struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node = file->private_data;
    if (node->instance->read_only) return;
    struct fat_mount *m = fm(node->instance);
    struct fat_inode *i = fi(node); struct kernel_vfs_timespec time = now();
    {
        KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
        if (!access_time_needed(i,time,file->mount->atime_policy)) return;
    }
    KERNEL_LOCK_SCOPE(mutation);
    if (!file->write_lease) kernel_vfs_mutation_lock(file->mount,&mutation);
    if (!kernel_vfs_file_atime_enabled(file)) return;
    time=now();
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    if (access_time_needed(i,time,file->mount->atime_policy)) {
        i->atime = time; i->times_dirty = 1;
    }
}

static int modified(struct kernel_vfs_file *file, uint64_t offset, int append)
{
    (void)offset; (void)append;
    struct kernel_vfs_node *node = file->private_data;
    struct fat_mount *m = fm(node->instance);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    int r = fat_error(node->instance); if (r) return r;
    fi(node)->mtime = fi(node)->ctime = now();
    /* Hot reads/writes can run on the calling CPU. Actual metadata I/O stays
     * with writeback/fsync's CPU0 owner, including a write that later faults. */
    fi(node)->times_dirty = 1;
    return 0;
}
static int set_times(struct kernel_vfs_file *file, const struct kernel_vfs_timespec times[2])
{
    if (times) for (unsigned j = 0; j < 2; j++)
        if (times[j].nanoseconds != KERNEL_VFS_UTIME_NOW && times[j].nanoseconds != KERNEL_VFS_UTIME_OMIT &&
            (times[j].nanoseconds < 0 || times[j].nanoseconds >= 1000000000)) return -KERNEL_EINVAL;
    if (times && times[0].nanoseconds == KERNEL_VFS_UTIME_OMIT && times[1].nanoseconds == KERNEL_VFS_UTIME_OMIT) return 0;
    struct kernel_vfs_node *node = file->private_data;
    KERNEL_LOCK_SCOPE(io); kernel_vfs_node_lock(node, &io, 1);
    struct fat_mount *m = fm(node->instance);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    if (node->instance->read_only) return -KERNEL_EROFS;
    int allowed=kernel_vfs_inode_times_allowed(node,times); if (allowed) return allowed;
    int r = fat_error(node->instance); if (r) return r;
    struct fat_inode *i = fi(node); struct kernel_vfs_timespec time = now();
    if (!times || times[0].nanoseconds != KERNEL_VFS_UTIME_OMIT)
        i->atime = !times || times[0].nanoseconds == KERNEL_VFS_UTIME_NOW ? time : times[0];
    if (!times || times[1].nanoseconds != KERNEL_VFS_UTIME_OMIT)
        i->mtime = !times || times[1].nanoseconds == KERNEL_VFS_UTIME_NOW ? time : times[1];
    i->ctime = time;
    return store_inode(m, i);
}
static int set_mode(struct kernel_vfs_file *file, uint32_t mode)
{
    struct kernel_vfs_node *node = file->private_data;
    KERNEL_LOCK_SCOPE(io); kernel_vfs_node_lock(node, &io, 1);
    struct fat_mount *m = fm(node->instance);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    if (m->instance.read_only) return -KERNEL_EROFS;
    int allowed=kernel_vfs_chmod_allowed(node->uid,node->gid,&mode); if (allowed) return allowed;
    int r = fat_error(node->instance); if (r) return r;
    struct fat_inode *i = fi(node);
    if (mode & ~(KERNEL_VFS_S_IFMT | 0777U)) return -KERNEL_EPERM;
    bool directory = (i->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR;
    uint32_t allowed_mode = fat_mode(m, directory, false) & 0777U;
    uint32_t requested = mode & allowed_mode;
    if ((requested & 0555U) != (allowed_mode & 0555U) ||
        ((requested & 0222U) != (allowed_mode & 0222U) && (directory || (requested & 0222U))))
        return 0;
    if (!directory && (allowed_mode & 0222U))
        i->attribute_read_only = !(requested & 0222U);
    i->mode = fat_mode(m, directory, i->attribute_read_only);
    node->mode = file->mode = i->mode; i->ctime = now();
    return store_inode(m, i);
}
static int set_owner(struct kernel_vfs_file *file, uint32_t uid, uint32_t gid)
{
    struct kernel_vfs_node *node=file->private_data;
    KERNEL_LOCK_SCOPE(io);kernel_vfs_node_lock(node,&io,1);
    int allowed=kernel_vfs_chown_allowed(node->uid,node->gid,node->mode,uid,gid);if (allowed) return allowed;
    return (uid == node->uid || uid == UINT32_MAX) && (gid == node->gid || gid == UINT32_MAX)
        ? 0 : -KERNEL_EPERM;
}
static int flush_device(struct fat_mount *m)
{
    if (!m->pending_flush) return 0;
    int result=fail(m,block_error(kernel_block_flush(m->block)));
    if (!result) m->pending_flush=false;
    return result;
}

static int flush_locked(struct fat_mount *m)
{
    if (m->error) return m->error;
    collect_retired(m);
    if (!m->instance.read_only && m->fsinfo &&
        (m->recorded_free!=m->free_clusters || m->recorded_next!=m->next_free)) {
        uint8_t values[8]; put32(values, m->free_clusters); put32(values + 4, m->next_free);
        int r = bytes(m, (uint64_t)m->fsinfo * m->sector_size + 488, values, 8, 1);
        if (!r && m->backup_boot)
            r = bytes(m, (uint64_t)(m->backup_boot + m->fsinfo) * m->sector_size + 488, values, 8, 1);
        if (r) return r;
        m->recorded_free=m->free_clusters;
        m->recorded_next=m->next_free;
    }
    return flush_device(m);
}
static int flush(struct kernel_vfs_instance *instance)
{
    struct fat_mount *m = fm(instance);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    int error = fat_error(instance); if (error) return error;
    struct fat_inode *i;
    RB_FOREACH(i, fat_id_tree, &m->inodes) if (i->times_dirty) {
        int r = store_inode(m, i); if (r) return r;
    }
    return flush_locked(m);
}
static int sync_filesystem(struct kernel_vfs_mount *mount)
{ return flush(mount->private_data); }
static int sync_metadata(struct kernel_vfs_mount *mount)
{
    struct fat_mount *m = fm(mount->private_data);
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&m->metadata, &guard);
    return flush_locked(m);
}
static void sync_prepare(struct kernel_vfs_node *node, int data_only, struct kernel_vfs_sync_request *request)
{
    (void)data_only;
    struct fat_mount *m = fm(node->instance);
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    int r = fat_error(node->instance);
    if (!r && fi(node)->times_dirty) r = store_inode(m, fi(node));
    if (!r) r = flush_locked(m);
    kernel_vfs_sync_complete(request, r);
}
static int remount(struct kernel_vfs_mount *mount, int read_only)
{
    struct fat_mount *m=fm(mount->private_data);
    KERNEL_LOCK_SCOPE(metadata);
    kernel_mutex_lock(&m->metadata,&metadata);
    int r=fat_error(&m->instance);
    if (r) return r;
    if (!read_only) {
        kernel_page_cache_unbind_writeback(&m->instance.writeback);
        r=kernel_page_cache_bind_writeback(m->instance.page_cache,m->block,1,&m->instance.writeback);
        if (r) {
            if (kernel_page_cache_bind_writeback(m->instance.page_cache,m->block,0,&m->instance.writeback)) __builtin_trap();
            return r;
        }
    }
    uint32_t state;
    r=fat_get(m,1,&state);
    if (!r) r=fat_set(m,1,read_only ? state|0x08000000U : state&~0x08000000U);
    if (!r) r=flush_device(m);
    if ((read_only && !r) || (!read_only && r)) {
        kernel_page_cache_unbind_writeback(&m->instance.writeback);
        if (kernel_page_cache_bind_writeback(m->instance.page_cache,m->block,0,&m->instance.writeback)) __builtin_trap();
    }
    return r;
}

static int prepare_unmount(struct kernel_vfs_mount *mount)
{
    struct fat_mount *m = fm(mount->private_data);
    if (m->prepared) return 0;
    if (m->instance.external_files != kernel_vfs_internal_file_count(&m->instance)) return -KERNEL_EBUSY;
    m->instance.quiescing = 1;
    kernel_page_cache_stop_worker(m->instance.page_cache);
    if (m->error) return m->error;
    enum kernel_page_cache_status status = kernel_page_cache_purge_mount(m->instance.page_cache, mount);
    if (status != KERNEL_PAGE_CACHE_STATUS_OK)
        return status == KERNEL_PAGE_CACHE_STATUS_STATE ? -KERNEL_EBUSY : -KERNEL_EIO;
    if (!kernel_vfs_nodes_internal_idle(&m->instance)) return -KERNEL_EBUSY;
    while (m->instance.cleanup_nodes) {
        struct kernel_vfs_node *node = m->instance.cleanup_nodes;
        if (node->unlinked && !node->retired) {
            KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
            int r = trim_chain(m, fi(node), 0);
            if (r) return r;
            fi(node)->size = 0; node->retired = 1;
        }
        if (m->error) return m->error;
        if (!node->retired && node->unlinked) return -KERNEL_EIO;
        m->instance.cleanup_nodes = node->next;
        if (!node->closed) close_node(node);
        kernel_file_mapping_destroy(node); dispose(m, node);
    }
    if (!kernel_vfs_nodes_internal_idle(&m->instance)) return -KERNEL_EBUSY;
    KERNEL_LOCK_SCOPE(g); kernel_mutex_lock(&m->metadata, &g);
    struct fat_inode *i;
    RB_FOREACH(i, fat_id_tree, &m->inodes) if (i->times_dirty) {
        int r = store_inode(m, i); if (r) return r;
    }
    int r = flush_locked(m); if (r) return r;
    if (!m->instance.read_only) {
        uint32_t state; r = fat_get(m, 1, &state);
        if (!r) r = fat_set(m, 1, state | 0x08000000);
        if (!r) r=flush_device(m);
        if (r) return r;
    }
    for (struct kernel_vfs_node *node=m->instance.nodes;node;node=node->next) {
        if (node->unlinked && !node->retired) {
            int error=trim_chain(m,fi(node),0);if (error) return error;
            fi(node)->size=0;node->retired=1;
        }
        if (!node->closed) {close_node(node);node->closed=1;}
    }
    m->prepared = 1; return 0;
}
static int unmount(struct kernel_vfs_mount *mount)
{
    struct fat_mount *m = fm(mount->private_data);
    int r = prepare_unmount(mount); if (r) return r;
    if (m->instance.external_files || m->instance.nodes || mount->root_path) return -KERNEL_EBUSY;
    kernel_page_cache_unbind_writeback(&m->instance.writeback);
    kernel_block_release_claim(m->block, &m->instance.backend_mount);
    struct fat_inode *i;
    while ((i = RB_MIN(fat_id_tree, &m->inodes))) {
        if (__atomic_load_n(&i->handles, __ATOMIC_RELAXED)) __builtin_trap();
        RB_REMOVE(fat_id_tree, &m->inodes, i);
        if (i->linked && i->id != 1) RB_REMOVE(fat_entry_tree, &m->entries, i);
        dispose(m, i);
    }
    mount->private_data = 0; mount->state = VFS_MOUNT_STATE_EMPTY; mount->id = 0;
    dispose(m, m->sector); dispose(m, m->fat_sectors); dispose(m, m->zeros); dispose(m, m);
    return 0;
}
static int check_domain(const struct kernel_vfs_node *node, const struct kernel_heap *heap,
    const struct physical_page_allocator *allocator)
{
    if (!node || !node->instance || node->instance->ops != &fat_ops || node->closed || node->retired ||
        !node->mount || node->mount->private_data != node->instance || !node->backend_data ||
        node->instance->heap != heap || (node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG ||
        !kernel_page_cache_check_domain(node->instance->page_cache, heap, allocator)) return -KERNEL_EINVAL;
    return fi((struct kernel_vfs_node *)node)->id == node->inode ? 0 : -KERNEL_EINVAL;
}
static const struct kernel_vfs_backend fat_ops = {
    .type="vfat", .export = &fat_export, .create_with_handle = create_with_handle,
    .check_domain = check_domain,
    .error = fat_error, .root = root, .lookup = lookup, .entry_name = entry_name, .open = open_inode, .close_node = close_node,
    .create = create, .mkdir = mkdir_inode, .mknod = mknod_inode, .unlink = unlink_file, .rmdir = rmdir_inode,
    .rename = rename_inode, .release_unlinked = release_unlinked, .dir_entry = dir_entry,
    .bmap=fat_bmap, .swap_map=fat_swap_map,
    .direct_alignment=direct_alignment, .direct_write_limit=direct_write_limit,
    .pread = pread_inode, .reserve_write = reserve_write, .finish_reservation = finish_reservation,
    .writeback = writeback, .truncate = truncate_inode, .block_device = block_device,
    .writeback_allowed = writeback_allowed, .stat = stat_inode, .statfs = statfs,
    .accessed = accessed, .modified = modified, .set_times = set_times, .set_mode = set_mode, .set_owner = set_owner,
    .flush = flush, .sync_prepare = sync_prepare, .sync_filesystem = sync_filesystem,
    .sync_metadata = sync_metadata,
    .prepare_unmount = prepare_unmount, .remount = remount, .unmount = unmount,
};

static int scan_fats(struct fat_mount *m, unsigned media_id, uint32_t *state)
{
    bool compare = m->mirrored && m->fats > 1;
    size_t sector=m->sector_size,window=FAT_TRANSFER_BYTES;
    uint8_t *storage = NULL;
    for (;;) {
        size_t bytes = window > sector ? window * (compare ? 2 : 1) : compare ? sector : 0;
        if (!bytes) break;
        enum kernel_heap_status status = kernel_heap_allocate(m->instance.heap, bytes, (void **)&storage);
        if (status == KERNEL_HEAP_STATUS_OK) break;
        if (status != KERNEL_HEAP_STATUS_EMPTY) return -KERNEL_EIO;
        if (window == sector) return -KERNEL_ENOMEM;
        window /= 2;
    }
    uint8_t *active = window > sector ? storage : m->sector;
    uint8_t *mirror = compare ? (window > sector ? storage + window : storage) : NULL;
    uint64_t start = m->fat_start + m->active_fat * m->fat_bytes;
    uint64_t entries_bytes = (m->cluster_count + 2ULL) * 4;
    uint64_t scan_bytes = compare ? m->fat_bytes : ((entries_bytes + sector - 1) & ~(sector - 1ULL));
    int result = 0;
    for (uint64_t at = 0; at < scan_bytes;) {
        size_t count = scan_bytes - at < window ? (size_t)(scan_bytes - at) : window;
        if (mirror) {
            struct block_read_span spans[2]={
                {.offset=start+at,.buffer=active,.size=count},
                {.offset=start+m->fat_bytes+at,.buffer=mirror,.size=count},
            };
            result=block_error(kernel_block_read_batch(m->block,spans,2,NULL));
            if (!result && (spans[0].completed!=count || spans[1].completed!=count))
                result=-KERNEL_EIO;
        } else result=bytes(m,start+at,active,count,0);
        if (result) break;
        if (!at) {
            uint32_t media = le32(active) & 0x0fffffffU;
            *state = le32(active + 4) & 0x0fffffffU;
            if ((media & 0x0fffff00U) != 0x0fffff00U || (media & 255U) != media_id ||
                *state != 0x0fffffffU) {
                result = -KERNEL_EUCLEAN;
                break;
            }
        }
        if (mirror && memcmp(active,mirror,count)) { result=-KERNEL_EUCLEAN;break; }
        uint64_t end = at + count < entries_bytes ? at + count : entries_bytes;
        for (uint64_t entry=at?at:8;entry<end;) {
            const uint8_t *p=active+(entry-at);
            unsigned length=end-entry<32?end-entry:32;
            if (length==32) {
                uint64_t a,b,c,d;
                memcpy(&a,p,8);memcpy(&b,p+8,8);memcpy(&c,p+16,8);memcpy(&d,p+24,8);
                if (!(a|b|c|d)) {
                    m->free_clusters+=8;
                    entry+=32;
                    continue;
                }
            }
            for (unsigned i=0;i<length;i+=4) {
                uint32_t value=le32(p+i)&0x0fffffffU;
                if (!value) m->free_clusters++;
                else if (value<0x0ffffff8U && value!=0x0ffffff7U && !valid_cluster(m,value)) {
                    result=-KERNEL_EUCLEAN;
                    break;
                }
            }
            if (result) break;
            entry+=length;
        }
        if (result) break;
        at += count;
    }
    dispose(m, storage);
    return result;
}

int kernel_vfs_mount_fat32(struct kernel_vfs_mount *mount, struct kernel_block_device *block,
    struct kernel_heap *heap, struct kernel_page_cache *cache, int read_only,
    const struct kernel_vfat_options *options)
{
    if (!mount || mount->state || mount->private_data || !block || !block->logical_block_size || !heap || !cache ||
        cache->state != KERNEL_PAGE_CACHE_LIVE) return -KERNEL_EINVAL;
    if (!read_only && kernel_block_read_only(block)) return -KERNEL_EROFS;
    struct fat_mount *m=NULL;
    enum kernel_heap_status allocation=kernel_heap_allocate_zeroed(heap,1,sizeof(*m),(void **)&m);
    if (allocation) return allocation==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    m->block=block;m->instance.heap=heap;m->instance.page_cache=cache;
    if (options) m->options = *options;
    m->instance.backend_data=m;m->instance.ops=&fat_ops;m->instance.read_only=read_only!=0;
    m->handle_epoch = kernel_time_realtime_ns();
    mount->private_data=&m->instance;mount->id=kernel_vfs_allocate_mount_id();mount->state=VFS_MOUNT_STATE_CLEANUP;
    kernel_vfs_mount_initialize(mount);m->instance.device_id=block->device_number;m->mount=&m->instance.backend_mount;
    int r=kernel_block_claim_filesystem(block,m->mount);
    if (r) {mount->private_data=NULL;mount->id=mount->state=0;dispose(m,m);return r;}
    uint8_t boot[512];
    r=block_error(kernel_block_read_at(block,0,boot,sizeof(boot)));if (r) goto invalid;
    m->sector_at = UINT64_MAX; m->next_id = 2;
    m->fat_cached_at[0]=m->fat_cached_at[1]=UINT64_MAX;
    unsigned bps = le16(boot + 11), spc = boot[13], reserved = le16(boot + 14);
    unsigned fats = boot[16]; uint32_t sectors = le32(boot + 32), fat_sectors = le32(boot + 36);
    uint16_t flags = le16(boot + 40);
    uint64_t data_sector = reserved + (uint64_t)fats * fat_sectors;
    if (boot[510] != 0x55 || boot[511] != 0xaa || bps < 512 || bps > 4096 || (bps & (bps - 1)) ||
        bps < block->logical_block_size || bps % block->logical_block_size ||
        !spc || (spc & (spc - 1)) || spc > 128 || !reserved || !fats || fats > 2 ||
        !fat_sectors || le16(boot + 17) || le16(boot + 19) || le16(boot + 22) || le16(boot + 42) ||
        data_sector >= sectors || (uint64_t)sectors * bps > block->capacity_bytes ||
        (flags & ~0x008fU) || ((flags & 0x80) && (flags & 15) >= fats)) { r = -KERNEL_EINVAL; goto invalid; }
    m->sector_size = bps; m->cluster_size = bps * spc; m->sectors = sectors;
    m->fat_start = (uint64_t)reserved * bps; m->fat_bytes = (uint64_t)fat_sectors * bps;
    m->data_start = data_sector * bps; m->cluster_count = (sectors - data_sector) / spc;
    m->root_cluster = le32(boot + 44); m->fats = fats; m->mirrored = !(flags & 0x80);
    m->active_fat = m->mirrored ? 0 : flags & 15;
    if (m->cluster_count < 65525 || m->cluster_count >= 0x0ffffff5 ||
        m->fat_bytes / 4 < m->cluster_count + 2 || !valid_cluster(m, m->root_cluster)) {
        r = -KERNEL_EINVAL; goto invalid;
    }
    r = alloc(m, bps, (void **)&m->sector);
    if (!r) r=alloc(m,bps*fats,(void **)&m->fat_sectors);
    m->zero_bytes=m->cluster_size<FAT_TRANSFER_BYTES?m->cluster_size:FAT_TRANSFER_BYTES;
    if (!r) r = alloc(m, m->zero_bytes, (void **)&m->zeros);
    if (r) goto invalid;
    uint32_t state;
    r = scan_fats(m, boot[21], &state);
    if (r) goto invalid;
    /* FSInfo supplies an allocation hint; the count comes from scan_fats. */
    m->next_free = 2;
    unsigned info = le16(boot + 48), backup = le16(boot + 50);
    if (info && info < reserved) {
        r = sector_read(m, (uint64_t)info * bps, m->sector); m->sector_at = UINT64_MAX;
        if (r) goto invalid;
        if (le32(m->sector) == 0x41615252 && le32(m->sector + 484) == 0x61417272 && le32(m->sector + 508) == 0xaa550000) {
            m->fsinfo = info;
            m->recorded_free=le32(m->sector+488);
            m->recorded_next=le32(m->sector+492);
            uint32_t hint = le32(m->sector + 492); if (valid_cluster(m, hint)) m->next_free = hint;
            if (backup && backup != 0xffff && backup + info < reserved) m->backup_boot = backup;
        }
    }
    struct fat_inode *root_inode = 0; r = alloc(m, sizeof(*root_inode), (void **)&root_inode);
    if (r) goto invalid;
    root_inode->id = root_inode->parent = 1; root_inode->linked = 1;
    root_inode->mode = fat_mode(m, true, false); root_inode->first = m->root_cluster;
    root_inode->atime = root_inode->mtime = root_inode->ctime = now();
    if (RB_INSERT(fat_id_tree, &m->inodes, root_inode)) __builtin_trap();
    r = measure(m, root_inode); if (r) goto invalid;
    kernel_mutex_init(&m->metadata, 40, (uintptr_t)m);
    kernel_rwlock_init(&m->instance.reconfiguration, 19, (uintptr_t)&m->instance);
    kernel_mutex_init(&m->instance.namespace_lock, 20, (uintptr_t)&m->instance);
    kernel_raw_lock_init(&m->instance.error_lock, KERNEL_RAW_RANK_OBJECT);
    m->instance.writeback_block_size = bps;
    r=kernel_page_cache_bind_writeback(cache,block,!read_only,&m->instance.writeback);if (r) goto invalid;

    if (!read_only) {
        r = fat_set(m, 1, state & ~0x08000000U);
        if (!r) r=flush_device(m);
        if (r) return r; /* The failing mount still owns uncertain media I/O. */
    }
    mount->state = VFS_MOUNT_STATE_LIVE;m->instance.backend_mount.state=VFS_MOUNT_STATE_LIVE;
    kernel_vfs_mount_initialize(mount);
    return 0;
invalid:
    kernel_page_cache_unbind_writeback(&m->instance.writeback);
    while (!RB_EMPTY(&m->inodes)) {
        struct fat_inode *i = RB_MIN(fat_id_tree, &m->inodes); RB_REMOVE(fat_id_tree, &m->inodes, i); dispose(m, i);
    }
    kernel_block_release_claim(block,&m->instance.backend_mount);
    mount->private_data=NULL;mount->id=mount->state=0;
    dispose(m, m->sector); dispose(m, m->fat_sectors); dispose(m, m->zeros); dispose(m, m);
    return r;
}
