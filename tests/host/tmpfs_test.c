#include "../../fs/tmpfs.c"
#include "pseudo_fs_fixture.h"
#include <pthread.h>

/* Each actor owns its own directory. The mount has one remaining inode. */
static struct kernel_vfs_mount *shared_mount;
static pthread_barrier_t quota_gate;
static uint64_t directory_id[2];
static int created[2];

static void *compete_for_inode(void *arg)
{
    unsigned id=(uintptr_t)arg;
    mm_test_attach(id+1);
    struct kernel_vfs_mount *m=shared_mount;
    for (unsigned pass=0;pass<64;pass++) {
        pthread_barrier_wait(&quota_gate);
        int result=ops(m)->mkdir(m,directory_id[id],"child",0700,0);
        assert(!result || result==-KERNEL_ENOSPC);
        created[id]=!result;
        pthread_barrier_wait(&quota_gate);
        assert(created[0]+created[1]==1);
        if (!result) {
            assert(find(m,directory_id[id],"child",NULL));
            assert(!ops(m)->rmdir(m,directory_id[id],"child"));
        }
    }
    return NULL;
}

static void concurrent_quota(void)
{
    assert(!kernel_tmpfs_create(&heap,0,"nr_inodes=4",&shared_mount));
    struct kernel_vfs_mount *m=shared_mount;
    assert(instance(m)->namespace_parallel);
    assert(!pthread_barrier_init(&quota_gate,NULL,2));
    pthread_t actors[2];
    for (unsigned i=0;i<2;i++) {
        const char *name=i?"right":"left";
        assert(!ops(m)->mkdir(m,1,name,0700,0));
        directory_id[i]=find(m,1,name,NULL);
    }
    for (unsigned i=0;i<2;i++)
        assert(!pthread_create(&actors[i],NULL,compete_for_inode,(void *)(uintptr_t)i));
    for (unsigned i=0;i<2;i++) assert(!pthread_join(actors[i],NULL));
    assert(!pthread_barrier_destroy(&quota_gate));
    assert(space(m).free_inodes==1 && !ops(m)->unmount(m));
    puts("PASS independent tmpfs directories share one final inode credit");
}

static void mixed_directories(void)
{
    enum { DIRS = 16, ENTRIES = 160 };
    const uint32_t types[] = {KERNEL_VFS_S_IFDIR, KERNEL_VFS_S_IFREG,
        KERNEL_VFS_S_IFIFO, KERNEL_VFS_S_IFLNK};
    struct kernel_vfs_mount *m = 0;
    assert(!kernel_tmpfs_create(&heap, 0, "nr_inodes=0", &m));
    uint64_t dirs[DIRS], ids[DIRS][ENTRIES]; char path[64], name[32];
    for (unsigned d = 0; d < DIRS; d++) {
        snprintf(path, sizeof(path), "/dir%02u", d); assert(!ops(m)->mkdir(m, 1, path + 1, 0755,0));
        dirs[d] = find(m, 1, path + 1, 0);
    }
    /* Interleave directories and permute lexical order, forcing both lookup
     * ordering and cookie ordering to differ from allocation order. */
    for (unsigned j = 0; j < ENTRIES; j++) for (unsigned d = 0; d < DIRS; d++) {
        unsigned key = (j * 73) % ENTRIES;
        snprintf(name, sizeof(name), "entry%03u%s", key, key & 1 ? "-tail" : "");
        snprintf(path, sizeof(path), "/dir%02u/%s", d, name);
        if (key % 4 == 0) assert(!ops(m)->mkdir(m, dirs[d], name, 0700,0));
        else if (key % 4 == 3) assert(!ops(m)->symlink(instance(m), dirs[d], "../target", name));
        else assert(!ops(m)->mknod(instance(m), dirs[d], name, types[key % 4], 0600, 0,0));
        uint32_t mode; ids[d][key] = find(m, dirs[d], name, &mode);
        assert((mode & KERNEL_VFS_S_IFMT) == types[key % 4]);
    }
    for (unsigned d = 0; d < DIRS; d++) {
        struct kernel_vfs_file directory = {0}; open_id(m, dirs[d], &directory);
        uint64_t pos = 0; expect_entry(&directory, &pos, ".", dirs[d]);
        expect_entry(&directory, &pos, "..", 1);
        for (unsigned j = 0; j < ENTRIES; j++) {
            unsigned key = (j * 73) % ENTRIES;
            snprintf(name, sizeof(name), "entry%03u%s", key, key & 1 ? "-tail" : "");
            uint32_t mode; assert(find(m, dirs[d], name, &mode) == ids[d][key]);
            assert(expect_entry(&directory, &pos, name, ids[d][key]) == types[key % 4] >> 12);
        }
        expect_end(&directory, pos); close_file(&directory);
        struct kernel_vfs_stat st = stat_id(m, dirs[d]);
        assert(st.size == (ENTRIES + 2) * 20 && st.nlink == ENTRIES / 4 + 2);
    }
    assert(ops(m)->rmdir(m, 1, "dir00") == -KERNEL_ENOTEMPTY);
    for (unsigned j = ENTRIES; j-- > 0;) for (unsigned d = 0; d < DIRS; d++) {
        unsigned key = (j * 73) % ENTRIES;
        if (key % 3) continue;
        snprintf(name, sizeof(name), "entry%03u%s", key, key & 1 ? "-tail" : "");
        snprintf(path, sizeof(path), "/dir%02u/%s", d, name);
        assert(!(key % 4 == 0 ? ops(m)->rmdir(m, dirs[d], name) : ops(m)->unlink(m, dirs[d], name)));
        absent(m, dirs[d], name);
    }
    for (unsigned d = 0; d < DIRS; d++) {
        struct kernel_vfs_file directory = {0}; open_id(m, dirs[d], &directory);
        uint64_t pos = 2; unsigned remaining = 0, subdirs = 0;
        for (unsigned j = 0; j < ENTRIES; j++) {
            unsigned key = (j * 73) % ENTRIES;
            if (!(key % 3)) continue;
            snprintf(name, sizeof(name), "entry%03u%s", key, key & 1 ? "-tail" : "");
            expect_entry(&directory, &pos, name, ids[d][key]); remaining++; subdirs += !(key % 4);
        }
        expect_end(&directory, pos); close_file(&directory);
        struct kernel_vfs_stat st = stat_id(m, dirs[d]);
        assert(st.size == (remaining + 2) * 20 && st.nlink == subdirs + 2);
    }
    assert(!ops(m)->link(instance(m), ids[5][1], 1, "root-alias"));
    assert(!ops(m)->link(instance(m), ids[5][1], dirs[0], "directory-alias"));
    assert(stat_id(m, ids[5][1]).nlink == 3);
    assert(!ops(m)->unmount(m));
    puts("PASS tmpfs mixed directories: lookup, inode opens, cookie enumeration, sizes, links and teardown");
}

static void colliding_names(void)
{
    struct kernel_vfs_mount *m = NULL;
    assert(!kernel_tmpfs_create(&heap, 0, NULL, &m));
    const char *a = "jxhhllpukg", *b = "aalleiymut";
    assert(vfs_name_hash(a, strlen(a)) == vfs_name_hash(b, strlen(b)));
    regular(m, 1, a);
    regular(m, 1, b);
    uint64_t first = find(m, 1, a, NULL), second = find(m, 1, b, NULL);
    assert(first != second);
    assert(ops(m)->link(instance(m), first, 1, b) == -KERNEL_EEXIST);
    assert(!ops(m)->unlink(m, 1, b));
    absent(m, 1, b);
    assert(!ops(m)->link(instance(m), first, 1, b));
    assert(find(m, 1, b, NULL) == first);
    struct kernel_vfs_file dir = {0};
    open_id(m, 1, &dir);
    uint64_t pos = 2;
    expect_entry(&dir, &pos, a, first);
    expect_entry(&dir, &pos, b, first);
    expect_end(&dir, pos);
    close_file(&dir);
    assert(!ops(m)->unmount(m));
    puts("PASS tmpfs colliding names: distinct entries, duplicate rejection and cookie order after relink");
}

static void cookies_and_rename(void)
{
    struct kernel_vfs_mount *m = 0; assert(!kernel_tmpfs_create(&heap, 0, 0, &m));
    assert(!ops(m)->mkdir(m, 1, "left", 0755,0) && !ops(m)->mkdir(m, 1, "right", 0755,0));
    uint64_t left = find(m, 1, "left", 0), right = find(m, 1, "right", 0);
    regular(m, left, "alpha"); regular(m, left, "beta"); regular(m, left, "gamma");
    uint64_t alpha = find(m, left, "alpha", 0), gamma = find(m, left, "gamma", 0);
    struct kernel_vfs_file dir = {0}, saved = {0}; open_id(m, left, &dir); open_id(m, alpha, &saved);
    uint64_t pos = 2; expect_entry(&dir, &pos, "alpha", alpha); uint64_t resume = pos;
    assert(!ops(m)->unlink(m, left, "beta"));
    struct kernel_vfs_rename_result result = {0};
    assert(!ops(m)->rename(instance(m), left, "alpha", left, "zeta", 0, &result) && result.changed);
    result = (struct kernel_vfs_rename_result){0};
    assert(!ops(m)->rename(instance(m), left, "gamma", right, "moved", 0, &result) && result.changed);
    regular(m, left, "delta"); uint64_t delta = find(m, left, "delta", 0);
    for (unsigned seek = 0; seek < 2; seek++) {
        pos = resume; expect_entry(&dir, &pos, "zeta", alpha); expect_entry(&dir, &pos, "delta", delta);
        expect_end(&dir, pos);
    }
    regular(m, left, "epsilon"); uint64_t epsilon = find(m, left, "epsilon", 0);
    expect_entry(&dir, &pos, "epsilon", epsilon); expect_end(&dir, pos);
    result = (struct kernel_vfs_rename_result){0}; fail_allocation = 1;
    assert(ops(m)->rename(instance(m), right, "moved", left, "zeta", 0, &result) == -KERNEL_ENOMEM);
    assert(!result.changed && find(m, left, "zeta", 0) == alpha && find(m, right, "moved", 0) == gamma);
    assert(!ops(m)->rename(instance(m), right, "moved", left, "zeta", 0, &result));
    assert(result.changed && result.replaced_inode == alpha && result.replaced_last_link);
    struct kernel_vfs_stat st; assert(!ops(m)->stat(&saved, &st) && st.ino == alpha && !st.nlink);
    assert(find(m, left, "zeta", 0) == gamma); absent(m, right, "moved");
    assert(!ops(m)->mkdir(m, left, "sub", 0755,0)); uint64_t sub = find(m, left, "sub", 0);
    result = (struct kernel_vfs_rename_result){0};
    assert(ops(m)->rename(instance(m), 1, "left", sub, "cycle", 0, &result) == -KERNEL_EINVAL);
    assert(!ops(m)->rename(instance(m), left, "sub", right, "sub", 0, &result));
    struct kernel_vfs_file child = {0}; open_id(m, sub, &child); uint64_t dotdot = 1;
    expect_entry(&child, &dotdot, "..", right); close_file(&child);
    assert(stat_id(m, left).nlink == 2 && stat_id(m, right).nlink == 3);
    assert(!ops(m)->mkdir(m, right, "empty", 0755,0)); uint64_t replaced = find(m, right, "empty", 0);
    result = (struct kernel_vfs_rename_result){0};
    assert(!ops(m)->rename(instance(m), right, "sub", right, "empty", 0, &result));
    assert(result.replaced_inode == replaced && result.replaced_last_link && find(m, right, "empty", 0) == sub);
    assert(stat_id(m, right).nlink == 3 && !ops(m)->rmdir(m, right, "empty"));
    close_file(&saved); close_file(&dir); assert(!ops(m)->unmount(m));
    puts("PASS tmpfs cookie seek/resume across insert, remove and rename; replacement owners and directory parent links");
}

static void rollback_and_budgets(void)
{
    struct kernel_vfs_mount *m = 0;
    assert(!kernel_tmpfs_create(&heap, 0, "nr_inodes=4,nr_blocks=1", &m));
    struct kernel_heap_statistics before, after;
    struct kernel_vfs_statfs initial = space(m);
    struct kernel_vfs_file root={0}; open_id(m,1,&root);
    for (unsigned phase = 1;; phase++) {
        kernel_heap_get_statistics(&heap, &before); struct kernel_vfs_file f = {0};
        fail_allocation = phase;
        int status = ops(m)->create(m, root.private_data, "failed", 0600, &f,0);
        if (!status) {
            fail_allocation = 0; close_file(&f); assert(!ops(m)->unlink(m, 1, "failed")); break;
        }
        assert(status == -KERNEL_ENOMEM && !f.private_data);
        absent(m, 1, "failed"); assert(space(m).free_inodes == initial.free_inodes);
        kernel_heap_get_statistics(&heap, &after); assert(after.live_allocations == before.live_allocations);
        assert(stat_id(m, 1).size == 40);
    }
    struct kernel_vfs_file held = {0}; assert(!ops(m)->create(m, root.private_data, "data", 0600, &held,0));
    close_file(&root);
    struct kernel_vfs_node *node = held.private_data;
    uint64_t address; int created;
    assert(!kernel_memory_object_get_page(node->memory, 0, &address, &created) && created);
    memset(access_page(address), 0x5a, BOAROS_PAGE_SIZE); assert(!physical_page_release(&pages, address));
    ops(m)->memory_written(node, BOAROS_PAGE_SIZE);
    assert(space(m).free_blocks == 0 && pages.shared_anon_pages == 1);
    assert(!ops(m)->link(instance(m), node->inode, 1, "alias"));
    struct kernel_vfs_rename_result same = {0};
    assert(!ops(m)->rename(instance(m), 1, "data", 1, "alias", 0, &same) && !same.changed);
    assert(find(m, 1, "data", 0) == node->inode && find(m, 1, "alias", 0) == node->inode);
    fail_allocation = 1;
    assert(ops(m)->link(instance(m), node->inode, 1, "failed-link") == -KERNEL_ENOMEM);
    absent(m, 1, "failed-link"); assert(space(m).free_inodes == 1);
    regular(m, 1, "other");
    assert(ops(m)->link(instance(m), node->inode, 1, "full") == -KERNEL_ENOSPC);
    struct kernel_vfs_file alias = {0}; open_id(m, find(m, 1, "alias", 0), &alias);
    assert(((struct kernel_vfs_node *)alias.private_data)->memory == node->memory);
    struct kernel_vfs_stat st; assert(!ops(m)->stat(&held, &st) && st.nlink == 2);
    assert(!ops(m)->unlink(m, 1, "data") && space(m).free_inodes == 1);
    assert(!ops(m)->unlink(m, 1, "alias") && space(m).free_inodes == 1);
    unsigned char bytes[8]; size_t read;
    assert(!ops(m)->pread(node, 0, bytes, sizeof(bytes), &read) && read == sizeof(bytes));
    for (unsigned j = 0; j < sizeof(bytes); j++) assert(bytes[j] == 0x5a);
    assert(ops(m)->unmount(m) == -KERNEL_EBUSY);
    struct kernel_memory_object *backing = node->memory;
    assert(!kernel_memory_object_acquire(backing));
    close_file(&alias); assert(space(m).free_blocks == 0); close_file(&held);
    /* The namespace can retire the inode before the last mapping goes away. */
    assert(space(m).free_inodes == 2 && !space(m).free_blocks);
    assert(!kernel_memory_object_find_page(backing,0,&address));
    assert(*(unsigned char *)access_page(address) == 0x5a);
    assert(!physical_page_release(&pages,address));
    kernel_memory_object_release(&backing);
    assert(space(m).free_blocks == 1 && space(m).free_inodes == 2 && !pages.shared_anon_pages);
    char target[160]; memset(target, 'x', sizeof(target) - 1); target[sizeof(target) - 1] = 0;
    assert(!ops(m)->symlink(instance(m), 1, target, "long-link"));
    assert(ops(m)->symlink(instance(m), 1, target, "over-budget") == -KERNEL_ENOSPC);
    absent(m, 1, "over-budget"); assert(space(m).free_inodes == 1);
    assert(!ops(m)->unmount(m) && !pages.shared_anon_pages);
    puts("PASS tmpfs create/link OOM rollback, hardlink quota, deleted open inode/page ownership and long symlink quota cleanup");
}

static void access_times(void)
{
    struct kernel_vfs_mount *m = NULL;
    struct kernel_vfs_file file = {0};
    assert(!kernel_tmpfs_create(&heap,0,"",&m));
    regular(m,1,"access");
    open_id(m,find(m,1,"access",NULL),&file);
    struct tmp_inode *i = ti(file.private_data);
    uint64_t start = clock_ns;
    ops(m)->accessed(&file);
    assert(clock_ns == start+1 && i->atime.nanoseconds == (int64_t)(clock_ns%1000000000));
    ops(m)->accessed(&file);
    assert(i->atime.nanoseconds == (int64_t)((start+1)%1000000000));
    clock_ns += UINT64_C(86400)*1000000000;
    ops(m)->accessed(&file);
    assert(i->atime.seconds == (int64_t)(start/1000000000)+86400);
    m->atime_policy = VFS_ATIME_STRICT;
    ops(m)->accessed(&file);
    assert(i->atime.nanoseconds == (int64_t)(clock_ns%1000000000));
    close_file(&file);
    assert(!ops(m)->unmount(m));
    puts("PASS tmpfs access time after modification, daily refresh and strict updates");
}

static void cookie_exhaustion(void)
{
    struct kernel_vfs_mount *m = 0; assert(!kernel_tmpfs_create(&heap, 0, 0, &m));
    regular(m, 1, "old"); regular(m, 1, "destination");
    uint64_t old = find(m, 1, "old", 0), destination = find(m, 1, "destination", 0);
    /* Exhaustion cannot be reached by a finite practical test workload. */
    tm(instance(m))->next_cookie = UINT64_MAX;
    struct kernel_vfs_rename_result result = {0};
    assert(ops(m)->rename(instance(m), 1, "old", 1, "destination", 0, &result) == -KERNEL_EOVERFLOW);
    assert(!result.changed && find(m, 1, "old", 0) == old && find(m, 1, "destination", 0) == destination);
    assert(ops(m)->mknod(instance(m), 1, "new", KERNEL_VFS_S_IFREG, 0600, 0,0) == -KERNEL_EOVERFLOW);
    assert(ops(m)->link(instance(m), old, 1, "new") == -KERNEL_EOVERFLOW);
    assert(!ops(m)->unmount(m));
    puts("PASS tmpfs exhausted cookies reject create/link/rename without replacing names");
}
static void punch_boundaries(void)
{
    struct kernel_vfs_mount *mount=0;assert(!kernel_tmpfs_create(&heap,0,"nr_blocks=3",&mount));
    struct kernel_vfs_file file={0},root={0};open_id(mount,1,&root);
    assert(!ops(mount)->create(mount,root.private_data,"punched",0600,&file,0));
    close_file(&root);
    struct kernel_vfs_node *node=file.private_data;
    for(unsigned i=0;i<3;i++) {
        uint64_t page;int created;assert(!kernel_memory_object_get_page(node->memory,i,&page,&created)&&created);
        memset(access_page(page),0x71,BOAROS_PAGE_SIZE);assert(!physical_page_release(&pages,page));
    }
    ops(mount)->memory_written(node,3*BOAROS_PAGE_SIZE);
    uint64_t actual;int changed;
    assert(!ops(mount)->fallocate(node,0,0,BOAROS_PAGE_SIZE,&actual,&changed));
    assert(changed&&actual==3*BOAROS_PAGE_SIZE&&!space(mount).free_blocks);
    assert(!ops(mount)->fallocate(node,3,13,2*BOAROS_PAGE_SIZE+16,&actual,&changed)&&changed);
    assert(actual==3*BOAROS_PAGE_SIZE&&space(mount).free_blocks==1&&pages.shared_anon_pages==2);
    unsigned char bytes[3*BOAROS_PAGE_SIZE];size_t done;
    assert(!ops(mount)->pread(node,0,bytes,sizeof(bytes),&done)&&done==sizeof(bytes));
    for(size_t i=0;i<sizeof(bytes);i++)assert(bytes[i]==(i<13||i>=2*BOAROS_PAGE_SIZE+29?0x71:0));
    assert(!ops(mount)->fallocate(node,3,2*BOAROS_PAGE_SIZE,2*BOAROS_PAGE_SIZE,&actual,&changed)&&changed);
    assert(actual==3*BOAROS_PAGE_SIZE&&space(mount).free_blocks==2);
    assert(!ops(mount)->unlink(mount,1,"punched"));close_file(&file);
    assert(space(mount).free_blocks==3&&!ops(mount)->unmount(mount));
    puts("PASS tmpfs punch: preserved EOF and boundary bytes, full-page quota return, preallocation reuses resident pages");
}

int main(void)
{
    mm_test_attach(0); struct boot_memory_layout layout = {0}; layout.usable_count = 1;
    layout.usable[0].base = (uintptr_t)pool; layout.usable[0].size = sizeof(pool);
    assert(!physical_page_allocator_init(&pages, &layout));
    assert(!physical_page_allocator_bind_access(&pages, access_page));
    assert(!physical_page_allocator_finalize(&pages) && !kernel_heap_init(&heap, &pages, page_address));
    uint64_t baseline = physical_page_available(&pages);
    mixed_directories(); colliding_names(); cookies_and_rename(); rollback_and_budgets(); cookie_exhaustion();punch_boundaries();
    access_times();
    concurrent_quota();
    struct kernel_heap_statistics s; kernel_heap_get_statistics(&heap, &s);
    assert(!s.live_allocations && !s.current_pages && !pages.shared_anon_pages);
    assert(physical_page_available(&pages) == baseline && !physical_page_allocator_audit(&pages));
    puts("PASS tmpfs final heap, page and mount owners returned");
}
