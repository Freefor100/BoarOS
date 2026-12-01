#define main file_io_main
#include "file_io_concurrency.c"
#undef main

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
    assert(!kernel_vfs_remount(root, 1U, NULL));
    assert(!kernel_vfs_path_release(&root));
    assert(!kernel_vfs_unmount(mount));

    mount = NULL;
    assert(!kernel_vfs_disk_create(heap, dev, 0, "/dev/test", "ext3", NULL, &mount));
    assert(!kernel_vfs_open(mount, "/file", &file));
    assert(!kernel_vfs_pread(&file, 0, data, sizeof(data), &done, NULL));
    assert(done == 7 && !memcmp(data, "persist", 7));
    assert(!kernel_vfs_close(&file));
    assert(!kernel_vfs_unmount(mount));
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
    assert(!kernel_vfs_disk_create(heap, dev, 0, "/dev/test", "ext2", NULL, &mount));
    assert(!kernel_vfs_path_root(mount, heap, &root));
    for (unsigned i = 0; i < sizeof(nodes) / sizeof(nodes[0]); i++) {
        assert(!kernel_vfs_mknod_at(root, root, nodes[i].name, nodes[i].mode, nodes[i].device, 0));
        assert(kernel_vfs_mknod_at(root, root, nodes[i].name, nodes[i].mode, nodes[i].device, 0)
            == -KERNEL_EEXIST);
    }
    assert(!kernel_vfs_path_release(&root));
    assert(!kernel_vfs_unmount(mount));
    mount = NULL;
    assert(!kernel_vfs_disk_create(heap, dev, 1, "/dev/test", "ext2", NULL, &mount));
    assert(!kernel_vfs_path_root(mount, heap, &root));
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
        .read = read_image, .write = write_image, .flush = flush_image,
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
