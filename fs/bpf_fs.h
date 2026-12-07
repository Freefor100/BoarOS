#ifndef BOAROS_BPF_FS_H
#define BOAROS_BPF_FS_H
#include "vfs_objects.h"
struct bpf_fs_entry {
    uint64_t parent;
    const char *name;
    const void *data;
    size_t size;
    uint32_t mode;
    uint8_t image_backed;
};
struct bpf_fs_attribute {
    uint64_t parent;
    const char *name;
    uint64_t key, generation;
    int (*snapshot)(uint64_t key, uint64_t generation, struct kernel_heap *,
        char **, size_t *);
    int (*store)(uint64_t key, uint64_t generation, struct kernel_heap *, const char *, size_t);
};
#define BPF_METADATA_DYNAMIC (UINT64_C(1)<<63)
struct bpf_fs_dynamic {
    int (*lookup)(uint64_t, const char *, size_t, uint64_t *, uint32_t *);
    int (*entry)(uint64_t, uint64_t, uint64_t *, uint64_t *, uint8_t *, char *, size_t);
    int (*stat)(uint64_t, struct kernel_vfs_stat *);
    int (*snapshot)(uint64_t, struct kernel_heap *, char **, size_t *);
    int (*readlink)(uint64_t, char *, size_t, size_t *);
};
int bpf_metadata_mount_dynamic(struct kernel_heap *,uint64_t flags,uint64_t magic,
    const struct bpf_fs_entry *,size_t,const struct bpf_fs_attribute *,size_t,
    const struct bpf_fs_dynamic *,struct kernel_vfs_mount **);
int bpf_metadata_mount(struct kernel_heap *,uint64_t flags,uint64_t magic,
    const struct bpf_fs_entry *,size_t count,struct kernel_vfs_mount **);
int bpf_metadata_mount_attributes(struct kernel_heap *,uint64_t flags,uint64_t magic,
    const struct bpf_fs_entry *,size_t count,const struct bpf_fs_attribute *,size_t attributes,
    struct kernel_vfs_mount **);
#endif
