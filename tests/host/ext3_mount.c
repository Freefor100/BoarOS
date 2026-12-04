#define main file_io_main
#include "file_io_concurrency.c"
#undef main
#include "../../fs/ext4_backend.h"
#include <ext4_fs.h>

static int (*close_block)(struct ext4_blockdev *);
static unsigned close_calls;
static int fail_ext2_data_write;

static enum kernel_block_status write_test_image(void *context,uint64_t offset,
    const void *data,size_t size)
{
    if (fail_ext2_data_write && size>=4096 && !memcmp(data,"NNNNNNNNNNNNNNNN",16)) {
        fail_ext2_data_write=0;
        return KERNEL_BLOCK_STATUS_IO;
    }
    return write_image(context,offset,data,size);
}

static int close_block_once_fails(struct ext4_blockdev *device)
{
    if (++close_calls==1) return EIO;
    return close_block(device);
}

static void check_ext3(struct kernel_heap *heap, uint64_t dev)
{
    struct kernel_vfs_mount *mount = NULL;
    struct kernel_vfs_path *root = NULL;
    struct kernel_vfs_file file = {0};
    size_t done;
    char data[8];

    assert(!kernel_vfs_disk_create(heap, dev, 1, "/dev/test", "ext3", NULL, &mount));
    struct kernel_vfs_instance *instance = mount->private_data;
    assert(!strcmp(instance->ops->type, "ext3") && instance->read_only);
    assert(!kernel_vfs_path_root(mount, heap, &root));
    assert(!kernel_vfs_remount(root, 0, NULL));
    assert(!kernel_vfs_create_at(root, root, "file", 0600, &file, 0));
    assert(!kernel_vfs_pwrite(&file, 0, "persist", 7, &done) && done == 7);
    assert(!kernel_vfs_close(&file));
    assert(!kernel_vfs_create_at(root, root, "indirect", 0600, &file, 0));
    struct kernel_vfs_node *node=kernel_vfs_file_node(&file);
    struct lwext4_mount_adapter *owner=mount->private_data;
    size_t block_size=owner->device.lg_bsize;
    uint64_t offset=13*block_size+7;
    struct kernel_page_cache_range_statistics stats;
    kernel_page_cache_range_statistics(node->instance->page_cache,node,
        offset>>BOAROS_PAGE_SHIFT,offset>>BOAROS_PAGE_SHIFT,&stats);
    assert(!stats.dirty);
    assert(!kernel_vfs_pwrite(&file,offset,"block",5,&done) && done==5);
    kernel_page_cache_range_statistics(node->instance->page_cache,node,
        offset>>BOAROS_PAGE_SHIFT,offset>>BOAROS_PAGE_SHIFT,&stats);
    assert(stats.dirty);
    uint64_t observed=0;
    assert(!kernel_vfs_sync(&file,0,&observed));
    assert(!kernel_vfs_close(&file));
    assert(!kernel_vfs_remount(root, 1U, NULL));
    assert(!kernel_vfs_path_release(&root));
    assert(!kernel_vfs_unmount(mount));

    mount = NULL;
    assert(!kernel_vfs_disk_create(heap, dev, 0, "/dev/test", "ext3", NULL, &mount));
    assert(!kernel_vfs_open(mount, "/file", &file));
    assert(!kernel_vfs_pread(&file, 0, data, sizeof(data), &done, NULL));
    assert(done == 7 && !memcmp(data, "persist", 7));
    assert(!kernel_vfs_close(&file));
    assert(!kernel_vfs_open(mount,"/indirect",&file));
    assert(!kernel_vfs_pread(&file,offset-3,data,sizeof(data),&done,NULL) &&
        done==sizeof(data) && !memcmp(data,"\0\0\0block",sizeof(data)));
    assert(!kernel_vfs_close(&file));
    struct lwext4_mount_adapter *adapter=mount->private_data;
    struct kernel_block_device *block=adapter->block;
    close_block=adapter->interface.close;
    adapter->interface.close=close_block_once_fails;
    assert(kernel_vfs_unmount(mount)==-KERNEL_EIO && close_calls==1);
    assert(kernel_block_claimed(block) && adapter->mounted && adapter->interface.ph_refctr==1);
    assert(!kernel_vfs_unmount(mount));
    assert(close_calls==2 && !kernel_block_claimed(block));
}

static void check_ext2_nodes(struct kernel_heap *heap, uint64_t dev)
{
    const struct {
        const char *name;
        uint32_t mode;
        uint64_t device;
    } nodes[] = {
        {"fifo", KERNEL_VFS_S_IFIFO | 0620, 0},
        {"char", KERNEL_VFS_S_IFCHR | 0600, 0x103},
        {"block", KERNEL_VFS_S_IFBLK | 0600, dev},
    };
    struct kernel_vfs_mount *mount = NULL;
    struct kernel_vfs_path *root = NULL;
    struct kernel_vfs_file file={0};
    char payload[4123], readback[4123];
    size_t done;
    memset(payload,0x4e,sizeof(payload));
    assert(!kernel_vfs_disk_create(heap, dev, 0, "/dev/test", "ext2", NULL, &mount));
    assert(!kernel_vfs_path_root(mount, heap, &root));
    assert(!kernel_vfs_create_at(root,root,"appended",0600,&file,0));
    struct lwext4_mount_adapter *owner=mount->private_data;
    struct ext4_fs *fs=owner->device.fs;
    uint64_t free=ext4_sb_get_free_blocks_cnt(&fs->sb);
    assert(!kernel_vfs_pwrite(&file,0,payload,sizeof(payload),&done) && done==sizeof(payload));
    assert(ext4_sb_get_free_blocks_cnt(&fs->sb)==free && fs->delayed_blocks);
    struct kernel_vfs_node *file_node=kernel_vfs_file_node(&file);
    struct kernel_page_cache_range_statistics stats;
    kernel_page_cache_range_statistics(file_node->instance->page_cache,file_node,
        0,(sizeof(payload)-1)/BOAROS_PAGE_SIZE,&stats);
    assert(stats.dirty);
    assert(!kernel_vfs_pread(&file,0,readback,sizeof(readback),&done,NULL) &&
        done==sizeof(readback) && !memcmp(payload,readback,done));
    uint64_t offset=13*fs->bdev->lg_bsize+7, observed=0;
    assert(!kernel_vfs_pwrite(&file,offset,"block",5,&done) && done==5);
    assert(ext4_sb_get_free_blocks_cnt(&fs->sb)==free);
    fail_ext2_data_write=1;
    assert(kernel_vfs_sync(&file,0,&observed)==-KERNEL_EIO && !fail_ext2_data_write);
    assert(fs->delayed_blocks && !ext4_fsize(file_node->backend_data));
    assert(!kernel_vfs_sync(&file,0,&observed) && !fs->delayed_blocks && !fs->delayed_extent_blocks);
    assert(!kernel_vfs_close(&file));
    for (unsigned i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        assert(!kernel_vfs_mknod_at(root, root, nodes[i].name, nodes[i].mode, nodes[i].device, 0));
        assert(kernel_vfs_mknod_at(root, root, nodes[i].name, nodes[i].mode, nodes[i].device, 0)
            == -KERNEL_EEXIST);
    }
    assert(!kernel_vfs_create_at(root,root,"fill",0600,&file,0));
    free=ext4_sb_get_free_blocks_cnt(&fs->sb);
    static char chunk[65536];
    memset(chunk,0x91,sizeof(chunk));
    uint64_t filled=0;
    while (filled<32U*1024U*1024U) {
        int result=kernel_vfs_pwrite(&file,filled,chunk,sizeof(chunk),&done);
        filled+=done;
        if (result==-KERNEL_ENOSPC) break;
        assert(!result && done);
    }
    assert(filled && filled<32U*1024U*1024U);
    assert(kernel_vfs_pwrite(&file,filled,chunk,fs->bdev->lg_bsize,&done)==-KERNEL_ENOSPC && !done);
    observed=0;
    assert(!kernel_vfs_sync(&file,0,&observed) && !fs->delayed_blocks && !fs->delayed_extent_blocks);
    assert(!kernel_vfs_pread(&file,filled-1,readback,1,&done,NULL) && done==1 &&
        (unsigned char)readback[0]==0x91);
    assert(!kernel_vfs_ftruncate(&file,0));
    assert(ext4_sb_get_free_blocks_cnt(&fs->sb)==free);
    assert(!kernel_vfs_close(&file));
    assert(!kernel_vfs_path_release(&root));
    assert(!kernel_vfs_unmount(mount));
    mount = NULL;
    assert(!kernel_vfs_disk_create(heap, dev, 1, "/dev/test", "ext2", NULL, &mount));
    assert(!kernel_vfs_path_root(mount, heap, &root));
    assert(!kernel_vfs_open(mount,"/appended",&file));
    assert(!kernel_vfs_pread(&file,0,readback,sizeof(readback),&done,NULL) &&
        done==sizeof(readback) && !memcmp(payload,readback,done));
    assert(!kernel_vfs_pread(&file,offset-3,readback,8,&done,NULL) &&
        done==8 && !memcmp(readback,"\0\0\0block",8));
    assert(!kernel_vfs_close(&file));
    for (unsigned i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        struct kernel_vfs_path *node = NULL;
        struct kernel_vfs_stat stat;
        assert(!kernel_vfs_path_resolve(root, root, nodes[i].name, 0, &node));
        assert(!kernel_vfs_path_stat(node, &stat));
        assert(stat.mode == nodes[i].mode && stat.rdev == nodes[i].device);
        assert(!kernel_vfs_path_release(&node));
    }
    assert(!kernel_vfs_path_release(&root));
    assert(!kernel_vfs_unmount(mount));
}

int main(int argc, char **argv)
{
    assert(argc == 2 || argc == 3);
    mm_test_attach(0);
    mm_test_activate_task();
    struct physical_page_allocator pages = {0};
    struct kernel_heap heap = {0};
    initialize(&pages, &heap, arena, sizeof(arena));
    uint64_t available = physical_page_available(&pages);
    image = open(argv[1], O_RDWR);
    struct stat info;
    assert(image >= 0 && !fstat(image, &info));
    const uint64_t dev = KERNEL_BLOCK_DEVICE_NUMBER(109);
    struct kernel_block_device disk = {
        .read = read_image, .write = write_test_image, .flush = flush_image,
        .capacity_bytes = info.st_size, .logical_block_size = 512,
        .cache_mode = KERNEL_BLOCK_CACHE_WRITEBACK,
    };
    assert(!kernel_block_register(&disk, dev));
    if (argc == 2) check_ext3(&heap, dev);
    else if (!strcmp(argv[2], "ext2")) check_ext2_nodes(&heap, dev);
    else if (!strcmp(argv[2], "recover")) {
        struct kernel_vfs_mount *mount = NULL;
        struct kernel_vfs_file file = {0};
        char data[8];
        size_t done;
        assert(!kernel_vfs_disk_create(&heap, dev, 1, "/dev/test", "ext3", NULL, &mount));
        assert(!kernel_vfs_open(mount, "/file", &file));
        assert(!kernel_vfs_pread(&file, 0, data, sizeof(data), &done, NULL));
        assert(done == 7 && !memcmp(data, "replay!", 7));
        assert(!kernel_vfs_close(&file));
        assert(mount->read_only && !kernel_vfs_unmount(mount));
    } else {
        struct kernel_vfs_mount *mount = NULL;
        bool dirty = !strcmp(argv[2], "dirty");
        if (dirty) assert(!kernel_block_set_read_only(&disk, 1));
        int expected = dirty ? -KERNEL_EROFS : -KERNEL_EINVAL;
        assert(kernel_vfs_disk_create(&heap, dev, 1, "/dev/test", "ext3", NULL, &mount) == expected);
        assert(!mount);
    }
    assert(!kernel_block_claimed(&disk) && !kernel_block_unregister(&disk));
    assert(!close(image));
    struct kernel_heap_statistics stats;
    kernel_heap_get_statistics(&heap, &stats);
    assert(!stats.live_allocations && physical_page_available(&pages) == available);
    mm_test_finish();
    puts("PASS ext3 mount, filesystem type, writable transition and ownership");
    return 0;
}
