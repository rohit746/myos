// The VFS (vfs.c), with tmpfs and devfs: files, directories, mounts,
// devices, and the errors. Each test runs on a tmpfs of its own, with a
// devfs on its /dev, swapped in as "/" while it runs and freed afterwards;
// nothing it allocated may be left over.

#include <errno.h>
#include <kheap.h>
#include <ktest.h>
#include <string.h>
#include <vfs.h>

#define TEST_FILE_SIZE 10000 // bytes: grows the file a few times, across pages

#define VFS_KTEST(name)                                                                  \
    static void name##_body(struct ktest_state *ktest_state_);                          \
    KTEST(name) {                                                                        \
        uint64_t allocs0 = kheap_get_stats().allocations;                                \
        struct vnode *test_root = tmpfs_new();                                           \
        KASSERT(test_root != NULL);                                                      \
        struct vnode *real_root = vfs_swap_root(test_root);                              \
        if (vfs_mkdir("/dev") == 0 && vfs_mount("/dev", devfs_root()) == 0)              \
            name##_body(ktest_state_);                                                   \
        else                                                                             \
            KFAIL("could not mount devfs on /dev");                                      \
        vfs_swap_root(real_root);                                                        \
        tmpfs_free(test_root);                                                           \
        KEXPECT_EQ(kheap_get_stats().allocations, allocs0);                              \
    }                                                                                    \
    static void name##_body(struct ktest_state *ktest_state_)

static uint64_t ino_of(const char *path) {
    struct vfs_stat st;
    return vfs_stat(path, &st) == 0 ? st.ino : 0;
}

static uint8_t buf[TEST_FILE_SIZE], back[TEST_FILE_SIZE];

static void fill_buf(void) {
    for (size_t i = 0; i < sizeof buf; i++) buf[i] = (uint8_t)(i * 7 + i / 251);
}

VFS_KTEST(vfs_mkdir_and_its_errors) {
    KEXPECT_EQ(vfs_mkdir("/a"), 0);
    KEXPECT_EQ(vfs_mkdir("/a/b/"), 0);
    KEXPECT_EQ(vfs_mkdir("/a"), -EEXIST);
    KEXPECT_EQ(vfs_mkdir("/"), -EEXIST);
    KEXPECT_EQ(vfs_mkdir("/a/.."), -EEXIST);
    KEXPECT_EQ(vfs_mkdir("/nope/c"), -ENOENT);
    KEXPECT_EQ(vfs_mkdir("/dev/d"), -EROFS);
    char long_name[VFS_NAME_MAX + 3] = "/";
    memset(long_name + 1, 'x', VFS_NAME_MAX + 1);
    KEXPECT_EQ(vfs_mkdir(long_name), -ENAMETOOLONG);
    long_name[VFS_NAME_MAX + 1] = '\0';
    KEXPECT_EQ(vfs_mkdir(long_name), 0);
    struct vfs_stat st;
    KASSERT(vfs_stat("/a/b", &st) == 0);
    KEXPECT_EQ(st.type, VNODE_DIR);
    KEXPECT_EQ(strcmp(st.fs, "tmpfs"), 0);
}

VFS_KTEST(vfs_paths_dots_and_mounts) {
    KASSERT(vfs_mkdir("/a") == 0 && vfs_mkdir("/a/b") == 0);
    uint64_t b = ino_of("/a/b"), root = ino_of("/");
    KASSERT(b != 0 && root != 0);
    KEXPECT_EQ(ino_of("//a/./b/../b//"), b);
    KEXPECT_EQ(ino_of("/a/../../.."), root); // .. from /
    KEXPECT_EQ(ino_of("/dev/.."), root);     // .. out of a mount
    struct vfs_stat st;
    KASSERT(vfs_stat("/dev", &st) == 0);
    KEXPECT_EQ(strcmp(st.fs, "devfs"), 0);
    KEXPECT_EQ(st.size, 3);
    KEXPECT_EQ(vfs_stat("/a/missing", &st), -ENOENT);
}

// Written in pieces, read back in others.
VFS_KTEST(vfs_file_write_and_read) {
    KASSERT(vfs_mkdir("/a") == 0);
    int fd = vfs_open("/a/f", O_RDWR | O_CREAT);
    KASSERT(fd >= 0);
    fill_buf();
    for (size_t off = 0; off < sizeof buf; off += 999) {
        size_t n = sizeof buf - off < 999 ? sizeof buf - off : 999;
        KEXPECT_EQ(vfs_write(fd, buf + off, n), n);
    }
    KEXPECT_EQ(vfs_read(fd, back, 10), 0); // at the end
    KEXPECT_EQ(vfs_close(fd), 0);
    KEXPECT_EQ(vfs_close(fd), -EBADF);
    struct vfs_stat st;
    KASSERT(vfs_stat("/a/f", &st) == 0);
    KEXPECT_EQ(st.type, VNODE_FILE);
    KEXPECT_EQ(st.size, sizeof buf);

    fd = vfs_open("/a/f", O_RDONLY);
    KASSERT(fd >= 0);
    size_t off = 0;
    while (off < sizeof back) {
        int64_t n = vfs_read(fd, back + off, 4096 + 13);
        if (n <= 0) {
            KFAIL("read returned %ld at %zu", n, off);
            break;
        }
        off += (size_t)n;
    }
    KEXPECT_EQ(memcmp(buf, back, sizeof buf), 0);
    KEXPECT_EQ(vfs_read(fd, back, 1), 0); // past the end
    KEXPECT_EQ(vfs_write(fd, buf, 1), -EBADF);
    KEXPECT_EQ(vfs_readdir(fd, NULL), -ENOTDIR);
    vfs_close(fd);
}

// A second reference keeps a file open, with its offset, through a close.
VFS_KTEST(vfs_file_references) {
    int fd = vfs_open("/f", O_RDWR | O_CREAT);
    KASSERT(fd >= 0);
    KEXPECT_EQ(vfs_write(fd, "x", 1), 1);
    KEXPECT_EQ(vfs_hold(fd), 0);
    KEXPECT_EQ(vfs_close(fd), 0);
    KEXPECT_EQ(vfs_read(fd, back, 1), 0); // still open, still at the end
    KEXPECT_EQ(vfs_close(fd), 0);
    KEXPECT_EQ(vfs_hold(fd), -EBADF);
}

VFS_KTEST(vfs_truncate_and_append) {
    int fd = vfs_open("/f", O_RDWR | O_CREAT);
    KASSERT(fd >= 0);
    KEXPECT_EQ(vfs_write(fd, "0123456789", 10), 10);
    vfs_close(fd);
    fd = vfs_open("/f", O_WRONLY | O_TRUNC);
    KASSERT(fd >= 0);
    KEXPECT_EQ(vfs_read(fd, back, 1), -EBADF);
    KEXPECT_EQ(vfs_write(fd, "hi", 2), 2);
    vfs_close(fd);
    struct vfs_stat st;
    KASSERT(vfs_stat("/f", &st) == 0);
    KEXPECT_EQ(st.size, 2);
    fd = vfs_open("/f", O_WRONLY | O_APPEND);
    KASSERT(fd >= 0);
    KEXPECT_EQ(vfs_write(fd, "!", 1), 1);
    vfs_close(fd);
    KASSERT(vfs_stat("/f", &st) == 0);
    KEXPECT_EQ(st.size, 3);
}

// vfs_open() for a case that must fail: a file it opens anyway is closed,
// so that nothing is left open on the test's root when it is freed.
static int open_failing(const char *path, int flags) {
    int fd = vfs_open(path, flags);
    if (fd >= 0) vfs_close(fd);
    return fd;
}

VFS_KTEST(vfs_open_errors) {
    KASSERT(vfs_mkdir("/a") == 0);
    int fd = vfs_open("/a/f", O_RDWR | O_CREAT);
    KASSERT(fd >= 0);
    vfs_close(fd);
    KEXPECT_EQ(open_failing("/a/f/", O_RDONLY), -ENOTDIR);
    KEXPECT_EQ(open_failing("/a/f/g", O_RDWR | O_CREAT), -ENOTDIR);
    KEXPECT_EQ(open_failing("/a/new/", O_RDWR | O_CREAT), -EISDIR);
    KEXPECT_EQ(open_failing("/a/nope", O_RDONLY), -ENOENT);
    KEXPECT_EQ(open_failing("/a", O_WRONLY), -EISDIR);
    KEXPECT_EQ(open_failing("/a", O_ACCMODE), -EINVAL);
    KEXPECT_EQ(open_failing("/dev/new", O_WRONLY | O_CREAT), -EROFS);
}

// In creation order, and a directory can't be read as a file.
VFS_KTEST(vfs_readdir_in_creation_order) {
    KASSERT(vfs_mkdir("/a") == 0 && vfs_mkdir("/a/b") == 0 && vfs_mkdir("/a/c") == 0);
    int fd = vfs_open("/a", O_RDONLY);
    KASSERT(fd >= 0);
    struct vfs_dirent d = {0};
    KEXPECT_EQ(vfs_read(fd, back, 1), -EISDIR);
    KEXPECT_EQ(vfs_readdir(fd, &d), 1);
    KEXPECT_EQ(strcmp(d.name, "b"), 0);
    KEXPECT_EQ(d.type, VNODE_DIR);
    KEXPECT_EQ(vfs_readdir(fd, &d), 1);
    KEXPECT_EQ(strcmp(d.name, "c"), 0);
    KEXPECT_EQ(vfs_readdir(fd, &d), 0);
    vfs_close(fd);
}

VFS_KTEST(vfs_unlink_and_its_errors) {
    KASSERT(vfs_mkdir("/a") == 0 && vfs_mkdir("/a/b") == 0 && vfs_mkdir("/a/c") == 0);
    int fd = vfs_open("/a/b/f", O_RDWR | O_CREAT);
    KASSERT(fd >= 0);
    KEXPECT_EQ(vfs_unlink("/a/b/f"), -EBUSY); // open
    vfs_close(fd);
    KEXPECT_EQ(vfs_unlink("/a/b"), -ENOTEMPTY);
    KEXPECT_EQ(vfs_unlink("/a/b/f/"), -ENOTDIR);
    KEXPECT_EQ(vfs_unlink("/a/b/f"), 0);
    struct vfs_stat st;
    KEXPECT_EQ(vfs_stat("/a/b/f", &st), -ENOENT);
    KEXPECT_EQ(vfs_unlink("/a/b/f"), -ENOENT);
    KEXPECT_EQ(vfs_unlink("/a/b"), 0);
    KEXPECT_EQ(vfs_unlink("/dev"), -EBUSY); // a mount point
    KEXPECT_EQ(vfs_unlink("/dev/null"), -EPERM);
    KEXPECT_EQ(vfs_unlink("/"), -EBUSY);
    // A new entry goes after the ones left, not into the hole.
    KEXPECT_EQ(vfs_mkdir("/a/d"), 0);
    fd = vfs_open("/a", O_RDONLY);
    KASSERT(fd >= 0);
    struct vfs_dirent d = {0};
    KEXPECT_EQ(vfs_readdir(fd, &d), 1);
    KEXPECT_EQ(strcmp(d.name, "c"), 0);
    KEXPECT_EQ(vfs_readdir(fd, &d), 1);
    KEXPECT_EQ(strcmp(d.name, "d"), 0);
    KEXPECT_EQ(vfs_readdir(fd, &d), 0);
    vfs_close(fd);
}

VFS_KTEST(vfs_devices) {
    fill_buf();
    int fd = vfs_open("/dev/null", O_RDWR);
    KASSERT(fd >= 0);
    KEXPECT_EQ(vfs_write(fd, buf, sizeof buf), sizeof buf);
    KEXPECT_EQ(vfs_read(fd, back, 100), 0);
    vfs_close(fd);

    fd = vfs_open("/dev/zero", O_RDONLY);
    KASSERT(fd >= 0);
    memset(back, 0xaa, 300);
    KEXPECT_EQ(vfs_read(fd, back, 300), 300);
    int nonzero = 0;
    for (int i = 0; i < 300; i++)
        if (back[i]) nonzero++;
    KEXPECT_EQ(nonzero, 0);
    vfs_close(fd);

    fd = vfs_open("/dev/console", O_RDWR);
    KASSERT(fd >= 0);
    KEXPECT_EQ(vfs_write(fd, "", 0), 0);
    KEXPECT_EQ(vfs_read(fd, back, 0), 0); // more would wait for a key
    vfs_close(fd);

    fd = vfs_open("/dev/null", O_WRONLY);
    KASSERT(fd >= 0);
    KEXPECT_EQ(vfs_read(fd, back, 1), -EBADF);
    vfs_close(fd);

    fd = vfs_open("/dev", O_RDONLY);
    KASSERT(fd >= 0);
    struct vfs_dirent d = {0};
    int devices = 0;
    while (vfs_readdir(fd, &d) > 0) devices++;
    KEXPECT_EQ(devices, 3); // console, null, zero
    vfs_close(fd);
}

VFS_KTEST(vfs_out_of_descriptors) {
    int fds[VFS_MAX_FILES], opened = 0;
    for (; opened < VFS_MAX_FILES; opened++) {
        fds[opened] = vfs_open("/dev/null", O_RDONLY);
        if (fds[opened] < 0) break;
    }
    KEXPECT_EQ(opened, VFS_MAX_FILES); // none was open before
    KEXPECT_EQ(vfs_open("/dev/null", O_RDONLY), -EMFILE);
    for (int i = 0; i < opened; i++) vfs_close(fds[i]);
}
