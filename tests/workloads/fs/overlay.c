#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fanotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#ifndef AT_HANDLE_FID
#define AT_HANDLE_FID 0x200
#endif
#ifndef FSCONFIG_SET_STRING
#define FSCONFIG_SET_STRING 1
#define FSCONFIG_CMD_CREATE 6
#endif
#ifndef MOVE_MOUNT_F_EMPTY_PATH
#define MOVE_MOUNT_F_EMPTY_PATH 4
#endif

#define CHECK(test) do { if (!(test)) { \
    dprintf(2, "OVERLAY FAIL line=%d errno=%d %s\n", __LINE__, errno, #test); \
    _exit(1); \
} } while (0)

#define ROOT "/overlay-check"
#define LOWER ROOT "/lower"
#define UPPER ROOT "/upper"
#define WORK ROOT "/work"
#define VIEW ROOT "/view"
#define BIND ROOT "/bind"
#define OPTIONS "lowerdir=" LOWER ",upperdir=" UPPER ",workdir=" WORK
#define COPY_LENGTH (2 * 1024 * 1024)

static void create_file(const char *name, const char *bytes)
{
    int fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0640);
    CHECK(fd >= 0 && write(fd, bytes, strlen(bytes)) == (ssize_t)strlen(bytes) && !close(fd));
}

static void check_bytes(int fd, const char *expected)
{
    char content[32];
    size_t length = strlen(expected);
    CHECK(length < sizeof(content));
    CHECK(pread(fd, content, sizeof(content), 0) == (ssize_t)length &&
          !memcmp(content, expected, length));
}

static void check_file(const char *name, const char *expected)
{
    int fd = open(name, O_RDONLY);
    CHECK(fd >= 0);
    check_bytes(fd, expected);
    CHECK(!close(fd));
}

static void missing(const char *name)
{
    struct stat status;
    CHECK(lstat(name, &status) == -1 && errno == ENOENT);
}

static void join(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child &&
          WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void populate(void)
{
    CHECK(!mkdir(ROOT, 0755) && !mkdir(LOWER, 0755) && !mkdir(UPPER, 0755) &&
          !mkdir(WORK, 0755) && !mkdir(VIEW, 0755) && !mkdir(BIND, 0755));
    create_file(LOWER "/from", "original");
    create_file(LOWER "/target", "old");
    create_file(LOWER "/copied", "source");
    create_file(LOWER "/another", "another");
    create_file(LOWER "/hidden", "hidden");
    CHECK(!mkdir(LOWER "/nested", 0755) && !chmod(LOWER "/nested", 0777));
    create_file(LOWER "/nested/private", "private");
    CHECK(!chmod(LOWER "/nested/private", 0600));
    create_file(LOWER "/alpha", "lower");
    CHECK(!setxattr(LOWER "/alpha", "user.copyup", "value", 5, XATTR_CREATE));
    create_file(LOWER "/shared", "physical-lower");
    create_file(LOWER "/removed", "hide");
    create_file(LOWER "/upgrade", "old-version");
    create_file(LOWER "/backup", "hidden");
    create_file(UPPER "/shared", "upper");
    create_file(UPPER "/only-upper", "upper-only");
    CHECK(!mkdir(LOWER "/opaque", 0755));
    create_file(LOWER "/opaque/child", "child");
    char data[16384];
    memset(data, 's', sizeof(data));
    int fd = open(LOWER "/space", O_CREAT | O_EXCL | O_WRONLY, 0640);
    CHECK(fd >= 0);
    for (size_t written = 0; written < COPY_LENGTH; written += sizeof(data))
        CHECK(write(fd, data, sizeof(data)) == sizeof(data));
    CHECK(!fsync(fd) && !close(fd));
}

static void merged_directory(const char *const *names, size_t count)
{
    unsigned seen = 0;
    DIR *directory = opendir(VIEW);
    CHECK(directory);
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (!entry) {
            CHECK(!errno);
            break;
        }
        size_t index = 0;
        while (index < count && strcmp(entry->d_name, names[index]))
            index++;
        CHECK(index < count && !(seen & (1U << index)));
        seen |= 1U << index;
    }
    CHECK(seen == (1U << count) - 1 && !closedir(directory));
}

static int notify_open(const char *name, unsigned mark_type)
{
    int fd = (int)syscall(SYS_fanotify_init, FAN_CLASS_NOTIF | FAN_REPORT_FID | FAN_NONBLOCK,
                          O_RDONLY);
    CHECK(fd >= 0);
    CHECK(!syscall(SYS_fanotify_mark, fd, FAN_MARK_ADD | mark_type,
                   FAN_OPEN | FAN_CLOSE_NOWRITE, AT_FDCWD, name));
    return fd;
}

struct file_identity {
    struct statfs fs;
    _Alignas(struct file_handle) unsigned char bytes[sizeof(struct file_handle) + 128];
};

static void file_identity(const char *name, struct file_identity *identity)
{
    struct file_handle *handle = (void *)identity->bytes;
    int mount_id;
    handle->handle_bytes = sizeof(identity->bytes) - sizeof(*handle);
    CHECK(!statfs(name, &identity->fs));
    CHECK(!name_to_handle_at(AT_FDCWD, name, handle, &mount_id, AT_HANDLE_FID));
    CHECK(handle->handle_bytes > 0);
}

static void received_open(int fd, const struct file_identity *expected)
{
    _Alignas(struct fanotify_event_metadata) unsigned char bytes[512];
    struct fanotify_event_metadata *event = (void *)bytes;
    const struct file_handle *expected_handle = (const void *)expected->bytes;
    ssize_t count = read(fd, bytes, sizeof(bytes));
    CHECK(count > 0 && FAN_EVENT_OK(event, count) && event->event_len == (uint32_t)count);
    CHECK(event->fd == FAN_NOFD && event->mask == (FAN_OPEN | FAN_CLOSE_NOWRITE) &&
          event->pid == getpid());
    CHECK(event->metadata_len == sizeof(*event) &&
          (size_t)count >= sizeof(*event) + sizeof(struct fanotify_event_info_fid) +
                           sizeof(struct file_handle));
    const struct fanotify_event_info_fid *info = (const void *)(bytes + event->metadata_len);
    const struct file_handle *handle = (const void *)info->handle;
    CHECK(info->hdr.info_type == FAN_EVENT_INFO_TYPE_FID &&
          sizeof(*event) + info->hdr.len <= (size_t)count);
    CHECK(!memcmp(&info->fsid, &expected->fs.f_fsid, sizeof(info->fsid)) &&
          handle->handle_bytes == expected_handle->handle_bytes &&
          handle->handle_type == expected_handle->handle_type &&
          sizeof(*info) + sizeof(*handle) + handle->handle_bytes <= info->hdr.len &&
          !memcmp(handle->f_handle, expected_handle->f_handle, handle->handle_bytes));
    CHECK(read(fd, bytes, sizeof(bytes)) == -1 && errno == EAGAIN);
    CHECK(!close(fd));
}

static void watched_layers(void)
{
    struct file_identity lower, upper, merged;
    file_identity(LOWER "/alpha", &lower);
    file_identity(UPPER "/shared", &upper);
    file_identity(VIEW "/alpha", &merged);

    /* The backing inode and merged inode have independent event identities. */
    int lower_group = notify_open(LOWER "/alpha", FAN_MARK_INODE);
    int upper_group = notify_open(UPPER "/shared", FAN_MARK_INODE);
    int overlay_group = notify_open(VIEW "/alpha", FAN_MARK_INODE);
    int mount_group = notify_open(LOWER, FAN_MARK_MOUNT);
    CHECK(!mount(VIEW, BIND, NULL, MS_BIND, NULL));
    check_file(BIND "/alpha", "lower");
    check_file(BIND "/shared", "upper");
    CHECK(!umount(BIND));
    received_open(lower_group, &lower);
    received_open(upper_group, &upper);
    received_open(overlay_group, &merged);
    char bytes[256];
    CHECK(read(mount_group, bytes, sizeof(bytes)) == -1 && errno == EAGAIN);
    CHECK(!close(mount_group));
}

static void raced_copy_up(void)
{
    int original = open(VIEW "/alpha", O_RDONLY);
    CHECK(original >= 0);
    const char *mapping = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, original, 0);
    CHECK(mapping != MAP_FAILED && mapping[0] == 'l');
    int ready[2], start[2];
    CHECK(!pipe(ready) && !pipe(start));
    pid_t workers[2];
    for (unsigned i = 0; i < 2; i++) {
        workers[i] = fork();
        CHECK(workers[i] >= 0);
        if (workers[i] == 0) {
            char ticket;
            CHECK(!close(ready[0]) && !close(start[1]));
            CHECK(write(ready[1], "R", 1) == 1 && read(start[0], &ticket, 1) == 1);
            int fd = open(VIEW "/alpha", O_RDWR);
            CHECK(fd >= 0);
            CHECK(pwrite(fd, i ? "R" : "L", 1, i ? 4 : 0) == 1);
            CHECK(!fsync(fd) && !close(fd));
            _exit(0);
        }
    }
    CHECK(!close(ready[1]) && !close(start[0]));
    for (unsigned i = 0; i < 2; i++) {
        char ticket;
        CHECK(read(ready[0], &ticket, 1) == 1);
    }
    CHECK(write(start[1], "GG", 2) == 2 && !close(start[1]) && !close(ready[0]));
    join(workers[0]);
    join(workers[1]);
    check_bytes(original, "LoweR");
    CHECK(!memcmp(mapping, "lower", 5) && !munmap((void *)mapping, 4096));
    CHECK(!close(original));
    check_file(LOWER "/alpha", "lower");
    check_file(UPPER "/alpha", "LoweR");
    struct stat source, copy;
    CHECK(!stat(LOWER "/alpha", &source) && !stat(UPPER "/alpha", &copy));
    CHECK(source.st_mode == copy.st_mode && source.st_uid == copy.st_uid &&
          source.st_gid == copy.st_gid);
    char attribute[5];
    CHECK(getxattr(UPPER "/alpha", "user.copyup", attribute, sizeof(attribute)) == sizeof(attribute) &&
          !memcmp(attribute, "value", sizeof(attribute)));
}

static void mount_with_context(void)
{
    int fs = (int)syscall(SYS_fsopen, "overlay", 1);
    CHECK(fs >= 0);
    /* Each path is resolved when supplied, even if CREATE has a different cwd. */
    CHECK(!chdir(ROOT));
    CHECK(!syscall(SYS_fsconfig, fs, FSCONFIG_SET_STRING, "lowerdir", "lower", 0));
    CHECK(!syscall(SYS_fsconfig, fs, FSCONFIG_SET_STRING, "upperdir", "upper", 0));
    CHECK(!syscall(SYS_fsconfig, fs, FSCONFIG_SET_STRING, "workdir", "work", 0));
    CHECK(!chdir("/"));
    CHECK(!syscall(SYS_fsconfig, fs, FSCONFIG_CMD_CREATE, NULL, NULL, 0));
    int mount_fd = (int)syscall(SYS_fsmount, fs, 1, 0);
    CHECK(mount_fd >= 0 && !close(fs));
    CHECK(!syscall(SYS_move_mount, mount_fd, "", AT_FDCWD, VIEW, MOVE_MOUNT_F_EMPTY_PATH));
    CHECK(!close(mount_fd));
}

static void no_space_for_copy(void)
{
    const off_t step = 65536;
    int filler = open(ROOT "/filler", O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(filler >= 0);
    struct statfs stats;
    CHECK(!fstatfs(filler, &stats));
    off_t free_bytes = (off_t)stats.f_bfree * stats.f_bsize;
    /* The ABI runner supplies a private 32 MiB ext4 fixture. */
    CHECK(free_bytes > COPY_LENGTH && free_bytes < 64 * 1024 * 1024);
    off_t length = free_bytes - step;
    while (fallocate(filler, 0, 0, length)) {
        CHECK(errno == ENOSPC && length > free_bytes - COPY_LENGTH / 2);
        length -= step;
    }
    CHECK(!fstatfs(filler, &stats) && (off_t)stats.f_bfree * stats.f_bsize < COPY_LENGTH);
    CHECK(rename(VIEW "/space", VIEW "/partial") == -1 && errno == ENOSPC);
    missing(VIEW "/partial");
    missing(UPPER "/space");
    CHECK(open(VIEW "/space", O_RDWR) == -1 && errno == ENOSPC);
    missing(UPPER "/space");
    int fd = open(VIEW "/space", O_RDONLY);
    char byte;
    CHECK(fd >= 0 && read(fd, &byte, 1) == 1 && byte == 's' && !close(fd));
    CHECK(!close(filler) && !unlink(ROOT "/filler"));
    fd = open(VIEW "/space", O_RDWR);
    CHECK(fd >= 0 && pread(fd, &byte, 1, COPY_LENGTH - 1) == 1 && byte == 's');
    CHECK(!fsync(fd) && !close(fd));
}

static void copy_across_volumes(int in)
{
    const char *name = access("/with-vfat", F_OK) ? "vdb" : "vdc";
    char device[32], attribute[64];
    snprintf(device, sizeof(device), "/dev/%s", name);
    snprintf(attribute, sizeof(attribute), "/sys/class/block/%s/dev", name);
    CHECK(!mkdir("/sys", 0755) || errno == EEXIST);
    int sysfs = !mount("sysfs", "/sys", "sysfs", 0, NULL);
    CHECK(sysfs || errno == EBUSY);
    unsigned major = 252, minor = name[2] == 'b' ? 16 : 32;
    FILE *numbers = fopen(attribute, "r");
    if (numbers) CHECK(fscanf(numbers, "%u:%u", &major, &minor) == 2 && !fclose(numbers));
    CHECK(!mknod(device, S_IFBLK | 0600, makedev(major, minor)) || errno == EEXIST);
    CHECK(!mkdir(ROOT "/disk", 0755) && !mkdir(ROOT "/third", 0755));
    CHECK(!mount(device, ROOT "/disk", "ext4", 0, NULL));
    CHECK(!mkdir(ROOT "/disk/upper", 0755) && !mkdir(ROOT "/disk/work", 0755));
    CHECK(!mount("overlay", ROOT "/third", "overlay", 0,
                 "lowerdir=" LOWER ",upperdir=" ROOT "/disk/upper,workdir=" ROOT "/disk/work"));
    int out = open(ROOT "/third/copy", O_RDWR | O_CREAT, 0600);
    int lower = open(ROOT "/third/alpha", O_RDONLY);
    int plain_in = open(UPPER "/only-upper", O_RDONLY);
    int plain_out = open(ROOT "/disk/upper/copy", O_RDWR);
    CHECK(out >= 0 && lower >= 0 && plain_in >= 0 && plain_out >= 0);
    off_t from = 0, to = 0;
    CHECK(syscall(SYS_copy_file_range, in, &from, out, &to, 5, 0) == -1 &&
          errno == EXDEV && from == 0 && to == 0);
    CHECK(syscall(SYS_copy_file_range, lower, NULL, out, NULL, 5, 0) == -1 &&
          errno == EXDEV);
    CHECK(syscall(SYS_copy_file_range, in, NULL, out, NULL, 0, 0) == 0);
    CHECK(syscall(SYS_copy_file_range, plain_in, NULL, plain_out, NULL, 5, 0) == -1 &&
          errno == EXDEV);
    check_bytes(out, "");
    CHECK(!close(plain_out) && !close(plain_in) && !close(lower) && !close(out));
    CHECK(!umount(ROOT "/third") && !umount(ROOT "/disk"));
    if (sysfs) CHECK(!umount("/sys"));
}

static void copy_across_views(void)
{
    const char *view = ROOT "/second";
    CHECK(!mkdir(view, 0755) && !mkdir(ROOT "/upper2", 0755) &&
          !mkdir(ROOT "/work2", 0755));
    CHECK(!link(UPPER "/only-upper", ROOT "/upper2/alias"));
    CHECK(!mount("overlay", view, "overlay", 0,
                 "lowerdir=" LOWER ",upperdir=" ROOT "/upper2,workdir=" ROOT "/work2"));
    int in = open(VIEW "/only-upper", O_RDONLY);
    int out = open(ROOT "/second/copy", O_RDWR | O_CREAT, 0600);
    int alias = open(ROOT "/second/alias", O_RDWR);
    int plain = open(ROOT "/upper2/copy", O_RDONLY);
    CHECK(in >= 0 && out >= 0 && alias >= 0 && plain >= 0);

    off_t from = 0, to = 0;
    CHECK(syscall(SYS_copy_file_range, in, &from, out, &to, 10, 0) == 10);
    CHECK(from == 10 && to == 10 && lseek(in, 0, SEEK_CUR) == 0 &&
          lseek(out, 0, SEEK_CUR) == 0);
    check_bytes(plain, "upper-only");

    from = 0; to = 1;
    CHECK(syscall(SYS_copy_file_range, in, &from, alias, &to, 2, 0) == -1 &&
          errno == EINVAL && from == 0 && to == 1);
    check_bytes(alias, "upper-only");
    CHECK(syscall(SYS_copy_file_range, plain, NULL, out, NULL, 1, 0) == -1 &&
          errno == EXDEV);
    copy_across_volumes(in);
    CHECK(!close(plain) && !close(alias) && !close(out) && !close(in));
    CHECK(!umount(view));
    puts("OVERLAY CASE copy-range-cross-instance PASS");
}

static void multiple_lowers(void)
{
    const char *const second=ROOT "/lower:two";
    CHECK(!mkdir(second,0755) && !mount("tmpfs",second,"tmpfs",0,NULL));
    create_file(ROOT "/lower:two/alpha","shadowed");
    create_file(ROOT "/lower:two/second-only","second");
    CHECK(!mkdir(ROOT "/lower:two/opaque",0755));
    create_file(ROOT "/lower:two/opaque/second-child","merged directory");
    CHECK(!mount("overlay",VIEW,"overlay",MS_RDONLY,
                 "lowerdir=" LOWER ":" ROOT "/lower\\:two"));
    check_file(VIEW "/alpha","lower");
    check_file(VIEW "/second-only","second");
    check_file(VIEW "/opaque/child","child");
    check_file(VIEW "/opaque/second-child","merged directory");
    DIR *dir=opendir(VIEW);
    CHECK(dir);
    unsigned duplicates=0,second_entries=0;
    for (struct dirent *entry;(entry=readdir(dir));) {
        duplicates+=!strcmp(entry->d_name,"alpha");
        second_entries+=!strcmp(entry->d_name,"second-only");
    }
    CHECK(duplicates==1 && second_entries==1 && !closedir(dir) && !umount(VIEW));
    int fs=syscall(SYS_fsopen,"overlay",0);
    CHECK(fs>=0 && !syscall(SYS_fsconfig,fs,FSCONFIG_SET_STRING,"lowerdir+",LOWER,0) &&
          !syscall(SYS_fsconfig,fs,FSCONFIG_SET_STRING,"lowerdir+",second,0) &&
          !syscall(SYS_fsconfig,fs,FSCONFIG_CMD_CREATE,NULL,NULL,0));
    int fd=syscall(SYS_fsmount,fs,0,0);
    CHECK(fd>=0 && !syscall(SYS_move_mount,fd,"",AT_FDCWD,VIEW,MOVE_MOUNT_F_EMPTY_PATH));
    CHECK(!close(fd) && !close(fs));
    check_file(VIEW "/second-only","second");
    CHECK(!umount(VIEW) && !umount(second) && !rmdir(second));
}

static void rename_lower_files(void)
{
    int source = open(VIEW "/from", O_RDONLY);
    int victim = open(VIEW "/target", O_RDONLY);
    CHECK(source >= 0 && victim >= 0);
    CHECK(syscall(SYS_renameat2, AT_FDCWD, VIEW "/from", AT_FDCWD, VIEW "/target",
                  RENAME_NOREPLACE) == -1 && errno == EEXIST);
    CHECK(rename(VIEW "/from", VIEW "/nested") == -1 && errno == EISDIR);
    missing(UPPER "/from");

    /* First replace a lower-only target, then replace its promoted name. */
    CHECK(!rename(VIEW "/from", VIEW "/target"));
    missing(VIEW "/from");
    struct stat marker, before, after;
    CHECK(!lstat(UPPER "/from", &marker) && S_ISCHR(marker.st_mode) &&
          marker.st_rdev == makedev(0, 0));
    CHECK(!fstat(source, &before) && !stat(VIEW "/target", &after) &&
          before.st_ino == after.st_ino);
    check_file(VIEW "/target", "original");
    check_bytes(victim, "old");
    CHECK(!close(victim));
    int copied = open(VIEW "/copied", O_RDWR);
    CHECK(copied >= 0 && pwrite(copied, "S", 1, 0) == 1);
    CHECK(!rename(VIEW "/copied", VIEW "/target"));
    missing(VIEW "/copied");
    check_bytes(source, "original");
    CHECK(!close(source));
    CHECK(!rename(VIEW "/target", VIEW "/nested/final"));
    missing(VIEW "/target");
    check_file(VIEW "/nested/final", "Source");
    check_bytes(copied, "Source");
    CHECK(!fsync(copied) && !close(copied));
    check_file(LOWER "/from", "original");
    check_file(LOWER "/target", "old");
    check_file(LOWER "/copied", "source");

    /* A hidden destination counts as absent for RENAME_NOREPLACE. */
    CHECK(!unlink(VIEW "/hidden"));
    CHECK(!syscall(SYS_renameat2, AT_FDCWD, VIEW "/another", AT_FDCWD,
                   VIEW "/hidden", RENAME_NOREPLACE));
    missing(VIEW "/another");
    check_file(VIEW "/hidden", "another");
    check_file(LOWER "/hidden", "hidden");
    CHECK(!unlink(VIEW "/hidden"));
    /* The caller needs access to both directories. Only the mount owner
     * reads the lower file and creates the internal device marker. */
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!setgid(65534) && !setuid(65534));
        CHECK(open(VIEW "/nested/private", O_RDONLY) == -1 && errno == EACCES);
        CHECK(mknod(VIEW "/nested/device", S_IFCHR | 0600, makedev(1, 3)) == -1 && errno == EPERM);
        CHECK(rename(VIEW "/nested/private", VIEW "/forbidden") == -1 && errno == EACCES);
        CHECK(!rename(VIEW "/nested/private", VIEW "/nested/moved"));
        CHECK(open(VIEW "/nested/moved", O_RDONLY) == -1 && errno == EACCES);
        _exit(0);
    }
    join(child);
    missing(VIEW "/nested/private");
    check_file(VIEW "/nested/moved", "private");
    check_file(LOWER "/nested/private", "private");
    puts("OVERLAY CASE lower-rename copy-up whiteout replace credentials PASS");
}

static void replace_with_backup(void)
{
    CHECK(!unlink(VIEW "/backup"));
    CHECK(!link(VIEW "/upgrade",VIEW "/backup"));
    struct stat source, backup;
    CHECK(!stat(VIEW "/upgrade",&source) && !stat(VIEW "/backup",&backup));
    CHECK(source.st_ino==backup.st_ino && source.st_nlink==2 && backup.st_nlink==2);
    DIR *directory=opendir(VIEW);
    CHECK(directory);
    unsigned names=0;
    struct dirent *entry;
    while ((entry=readdir(directory))) {
        if (strcmp(entry->d_name,"upgrade") && strcmp(entry->d_name,"backup")) continue;
        CHECK(entry->d_ino==source.st_ino);
        names++;
    }
    CHECK(names==2 && !closedir(directory));
    int old=open(VIEW "/upgrade",O_RDONLY);
    CHECK(old>=0);
    create_file(VIEW "/replacement","new-version");
    CHECK(!rename(VIEW "/replacement",VIEW "/upgrade"));
    check_file(VIEW "/upgrade","new-version");
    check_file(VIEW "/backup","old-version");
    CHECK(!unlink(VIEW "/backup") && !fstat(old,&source) && !source.st_nlink);
    check_bytes(old,"old-version");
    CHECK(!close(old) && !unlink(VIEW "/upgrade"));
    missing(VIEW "/backup");
    missing(VIEW "/upgrade");
    check_file(LOWER "/upgrade","old-version");
    puts("OVERLAY CASE hardlink-copy-up-replace PASS");
}

static void alternate_upper(const char *type, const char *device)
{
    const char *backing = ROOT "/backing";
    const char *upper = ROOT "/backing/upper";
    const char *work = ROOT "/backing/work";
    const char *options = "lowerdir=" LOWER ",upperdir=" ROOT "/backing/upper,workdir=" ROOT "/backing/work";
    CHECK(!mkdir(ROOT, 0755) || errno == EEXIST);
    CHECK(!mkdir(LOWER, 0755) && !mkdir(VIEW, 0755) && !mkdir(backing, 0755));
    create_file(LOWER "/original", "lower");
    CHECK(!setxattr(LOWER "/original", "user.copyup", "value", 5, XATTR_CREATE));
    CHECK(!mkdir(LOWER "/directory", 0755));
    create_file(LOWER "/directory/child", "hidden");
    CHECK(!mount(device, backing, type, 0, NULL));
    CHECK(!mkdir(upper, 0755) && !mkdir(work, 0755));
    CHECK(!mount("overlay", VIEW, "overlay", 0, options));
    CHECK(!link(VIEW "/original", VIEW "/alias"));
    int old = open(VIEW "/original", O_RDWR);
    CHECK(old >= 0 && pwrite(old, "Upper", 5, 0) == 5 && !fsync(old));
    char attribute[5];
    CHECK(fgetxattr(old, "user.copyup", attribute, sizeof(attribute)) == 5 &&
          !memcmp(attribute, "value", sizeof(attribute)));
    check_file(VIEW "/alias", "Upper");
    CHECK(!unlink(VIEW "/original"));
    missing(VIEW "/original");
    check_bytes(old, "Upper");
    CHECK(!close(old));
    struct stat marker;
    CHECK(!lstat(ROOT "/backing/upper/original", &marker) &&
          S_ISCHR(marker.st_mode) && marker.st_rdev == makedev(0, 0));
    CHECK(!unlink(VIEW "/directory/child") && !rmdir(VIEW "/directory"));
    CHECK(!mkdir(VIEW "/directory", 0710));
    missing(VIEW "/directory/child");
    CHECK(!umount(VIEW));
    if (!strcmp(type, "ext2")) {
        CHECK(!umount(backing) && !mount(device, backing, type, 0, NULL));
    }
    CHECK(!mount("overlay", VIEW, "overlay", 0, options));
    missing(VIEW "/original");
    missing(VIEW "/directory/child");
    check_file(VIEW "/alias", "Upper");
    check_file(LOWER "/original", "lower");
    if (!strcmp(type, "tmpfs")) {
        CHECK(!mkdir(ROOT "/backing/a", 0755) && !mkdir(ROOT "/backing/b", 0755));
        CHECK(!mkdir(ROOT "/backing/a/dir", 0755));
        create_file(ROOT "/backing/b/file", "regular");
        struct stat parent, via_child;
        CHECK(!syscall(SYS_renameat2, AT_FDCWD, ROOT "/backing/a/dir",
                       AT_FDCWD, ROOT "/backing/b/file", RENAME_EXCHANGE));
        check_file(ROOT "/backing/a/dir", "regular");
        CHECK(!stat(ROOT "/backing/b", &parent) &&
              !stat(ROOT "/backing/b/file/..", &via_child) && parent.st_ino == via_child.st_ino);
        CHECK(!mkdir(ROOT "/backing/b/file/child", 0755));
        CHECK(syscall(SYS_renameat2, AT_FDCWD, ROOT "/backing/b/file",
                      AT_FDCWD, ROOT "/backing/b/file/child", RENAME_EXCHANGE) == -1 && errno == EINVAL);
    }
    CHECK(!umount(VIEW) && !umount(backing));
    CHECK(!unlink(LOWER "/directory/child") && !rmdir(LOWER "/directory") &&
          !unlink(LOWER "/original") && !rmdir(LOWER) && !rmdir(VIEW) && !rmdir(backing));
    printf("OVERLAY CASE upper=%s copy-up hardlink whiteout opaque remount PASS\n", type);
}

int main(int argc, char **argv)
{
    if (argc == 3) {
        alternate_upper(argv[1], argv[2]);
        return 0;
    }
    populate();
    CHECK(!mount("overlay", VIEW, "overlay", 0, OPTIONS));
    struct statfs status;
    CHECK(!statfs(VIEW, &status) && (unsigned long)status.f_type == 0x794c7630UL);
    rename_lower_files();
    replace_with_backup();
    check_file(VIEW "/alpha", "lower");
    check_file(VIEW "/shared", "upper");
    const char *const before[] = {".", "..", "alpha", "shared", "removed", "only-upper",
                                  "opaque", "space", "nested"};
    merged_directory(before, sizeof(before) / sizeof(*before));
    watched_layers();
    CHECK(!rename(VIEW "/only-upper", VIEW "/moved"));
    missing(VIEW "/only-upper");
    check_file(VIEW "/moved", "upper-only");
    CHECK(!rename(VIEW "/moved", VIEW "/only-upper"));
    create_file(VIEW "/rename-source", "new");
    create_file(VIEW "/rename-target", "old");
    int replaced=open(VIEW "/rename-target",O_RDONLY);
    CHECK(replaced>=0 && !rename(VIEW "/rename-source",VIEW "/rename-target"));
    check_file(VIEW "/rename-target","new");
    check_bytes(replaced,"old");
    CHECK(!close(replaced) && !unlink(VIEW "/rename-target"));
    raced_copy_up();
    no_space_for_copy();
    CHECK(!unlink(VIEW "/removed") && !unlink(VIEW "/shared"));
    CHECK(!unlink(VIEW "/opaque/child") && !rmdir(VIEW "/opaque") && !mkdir(VIEW "/opaque", 0710));
    if (!rename(VIEW "/opaque", VIEW "/opaque-moved")) {
        missing(VIEW "/opaque/child");
        CHECK(!rename(VIEW "/opaque-moved", VIEW "/opaque"));
    } else CHECK(errno == EXDEV);
    create_file(VIEW "/new", "created");
    int source=open(VIEW "/only-upper",O_RDONLY);
    int target=open(VIEW "/new",O_WRONLY|O_TRUNC);
    CHECK(source>=0 && target>=0);
    CHECK(syscall(SYS_copy_file_range,source,NULL,target,NULL,10,0)==10);
    CHECK(!fsync(target) && !close(source) && !close(target));
    copy_across_views();
    CHECK(!umount(VIEW));

    mount_with_context();
    missing(VIEW "/from");
    missing(VIEW "/copied");
    missing(VIEW "/target");
    missing(VIEW "/another");
    check_file(VIEW "/nested/final", "Source");
    missing(VIEW "/removed");
    missing(VIEW "/shared");
    missing(VIEW "/opaque/child");
    check_file(LOWER "/removed", "hide");
    check_file(LOWER "/shared", "physical-lower");
    check_file(LOWER "/opaque/child", "child");
    check_file(UPPER "/new", "upper-only");
    const char *const after[] = {".", "..", "alpha", "only-upper", "opaque", "new", "space", "nested"};
    merged_directory(after, sizeof(after) / sizeof(*after));
    struct file_identity merged;
    file_identity(VIEW "/alpha", &merged);
    int group = notify_open(VIEW "/alpha", FAN_MARK_INODE);
    check_file(VIEW "/alpha", "LoweR");
    int directory = open(VIEW, O_DIRECTORY | O_RDONLY);
    CHECK(directory >= 0 && !umount2(VIEW, MNT_DETACH));
    missing(VIEW "/alpha");
    received_open(group, &merged);
    int fd = openat(directory, "new", O_RDONLY);
    CHECK(fd >= 0);
    check_bytes(fd, "upper-only");
    CHECK(!close(fd) && !close(directory));
    multiple_lowers();
    puts("OVERLAY PASS scope copy-up whiteouts remount detach");
    return 0;
}
