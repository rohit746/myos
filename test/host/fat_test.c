// FAT volumes through the VFS, the FAT driver and the block cache, on disk
// images made by mkfs.fat. See host.h; scripts/host-test.sh runs these and
// checks the images with fsck.fat and mtools.

#include <block.h>
#include <errno.h>
#include <host.h>
#include <kheap.h>
#include <kprintf.h>
#include <string.h>
#include <vfs.h>

extern void (*const host_cmd_mount)(int argc, char **argv);

// ---------------------------------------------------------------------------
// A disk in memory
// ---------------------------------------------------------------------------

static uint8_t *image;
static size_t image_size;
static struct block_device disk = {.name = "sda", .model = "image", .where = "host"};
static uint64_t bad_first, bad_count; // sectors that can't be read or written

static bool is_bad(uint64_t lba, uint32_t count) { return lba < bad_first + bad_count && bad_first < lba + count; }

static int image_read(struct block_device *dev, uint64_t lba, uint32_t count, void *buf) {
    if (is_bad(lba, count)) return -EIO;
    memcpy(buf, image + lba * dev->sector_size, (size_t)count * dev->sector_size);
    return 0;
}

static int image_write(struct block_device *dev, uint64_t lba, uint32_t count, const void *buf) {
    if (is_bad(lba, count)) return -EIO;
    memcpy(image + lba * dev->sector_size, buf, (size_t)count * dev->sector_size);
    return 0;
}

static const struct block_ops image_ops = {.read = image_read, .write = image_write};

static void load_image(const char *path) {
    image = host_read_file(path, &image_size);
    CHECK(image_size >= 512, "%s is too small", path);
    disk.sector_size = image[11] | (uint32_t)image[12] << 8; // from the boot sector
    CHECK(disk.sector_size >= 512, "%s is not a FAT volume", path);
    disk.sector_count = image_size / disk.sector_size;
    disk.ops = &image_ops;
}

// The boot: a root filesystem, then the disk on /mnt/sda.
static bool mount_disk(char *line, size_t size) {
    vfs_init();
    block_register(&disk);
    return fat_mount_all(line, size);
}

static void mount_good_image(const char *path) {
    char line[128];
    load_image(path);
    CHECK(mount_disk(line, sizeof line), "%s: %s", path, line);
    struct vfs_stat st;
    CHECK(vfs_stat("/mnt/sda", &st) == 0, "%s was not mounted", path);
}

// ---------------------------------------------------------------------------
// The files a volume must hold
// ---------------------------------------------------------------------------

#define MAX_NODES 1500

struct node {
    char path[VFS_PATH_MAX + 1]; // below the volume's root: "/docs/a.txt"
    bool dir;
    uint8_t *data;
    size_t size;
};

static struct node nodes[MAX_NODES];
static size_t node_count;

static const char *full_path(const char *path) {
    static char buf[VFS_PATH_MAX + 1];
    CHECK((size_t)ksnprintf(buf, sizeof buf, "/mnt/sda%s", path) < sizeof buf, "path too long: %s", path);
    return buf;
}

static bool has_children(const struct node *n) {
    size_t len = strlen(n->path);
    for (size_t i = 0; i < node_count; i++)
        if (memcmp(nodes[i].path, n->path, len) == 0 && nodes[i].path[len] == '/') return true;
    return false;
}

// Exactly `size` bytes from the kernel's heap, so that a byte too far shows.
static uint8_t *random_bytes(struct rng *r, size_t size) {
    uint8_t *p = kmalloc(size);
    for (size_t i = 0; i < size; i++) p[i] = (uint8_t)rnd(r);
    return p;
}

// What the volume has at `n` is what `n` says.
static void check_node(const struct node *n) {
    const char *path = full_path(n->path);
    struct vfs_stat st;
    int err = vfs_stat(path, &st);
    CHECK(err == 0, "stat %s: %s", path, strerror(err));
    CHECK((st.type == VNODE_DIR) == n->dir, "%s has the wrong type", path);
    if (n->dir) return;
    CHECK(st.size == n->size, "%s has %zu bytes instead of %zu", path, (size_t)st.size, n->size);
    int fd = vfs_open(path, O_RDONLY);
    CHECK(fd >= 0, "open %s: %s", path, strerror(fd));
    static const size_t chunks[] = {4096, 700, 65536}; // whole sectors, and not
    size_t chunk = chunks[n->size % 3], at = 0;
    uint8_t *buf = kmalloc(chunk);
    for (;;) {
        int64_t got = vfs_read(fd, buf, chunk);
        CHECK(got >= 0, "read %s at %zu: %s", path, at, strerror((int)got));
        if (got == 0) break;
        CHECK(memcmp(buf, n->data + at, (size_t)got) == 0, "%s reads back wrong near byte %zu", path, at);
        at += (size_t)got;
    }
    CHECK(at == n->size, "%s ends after %zu bytes instead of %zu", path, at, n->size);
    kfree(buf);
    vfs_close(fd);
}

static void check_all(void) {
    for (size_t i = 0; i < node_count; i++) check_node(&nodes[i]);
}

// ---------------------------------------------------------------------------
// Changes, made on the volume and in `nodes`. -ENOSPC is an answer (nothing
// may have changed then); any other error is a failure.
// ---------------------------------------------------------------------------

// A file or directory `path`: 0 or -ENOSPC.
static int add_node(const char *path, bool dir) {
    CHECK(node_count < MAX_NODES, "MAX_NODES is too small");
    struct vfs_stat st;
    CHECK(vfs_stat(full_path(path), &st) == -ENOENT, "%s is there already", path);
    int err = dir ? vfs_mkdir(full_path(path)) : vfs_open(full_path(path), O_WRONLY | O_CREAT);
    if (!dir && err >= 0) err = vfs_close(err);
    CHECK(err == 0 || err == -ENOSPC, "making %s: %s", path, strerror(err));
    if (err) CHECK(vfs_stat(full_path(path), &st) == -ENOENT, "%s is there, but making it failed", path);
    if (err) return err;
    struct node *n = &nodes[node_count++];
    *n = (struct node){.dir = dir};
    memcpy(n->path, path, strlen(path) + 1);
    return 0;
}

static void remove_node(size_t i) {
    int err = vfs_unlink(full_path(nodes[i].path));
    CHECK(err == 0, "deleting %s: %s", nodes[i].path, strerror(err));
    kfree(nodes[i].data);
    nodes[i] = nodes[--node_count];
}

// Write `size` random bytes with one call: over the start of the file, or
// with O_APPEND after its end, or with O_TRUNC in place of what it held.
static int write_node(struct rng *r, struct node *n, size_t size, int flags) {
    int fd = vfs_open(full_path(n->path), O_WRONLY | flags);
    CHECK(fd >= 0, "open %s: %s", n->path, strerror(fd));
    if (flags & O_TRUNC) n->size = 0;
    uint8_t *data = random_bytes(r, size);
    int64_t wrote = size ? vfs_write(fd, data, size) : 0;
    CHECK(wrote == (int64_t)size || wrote == -ENOSPC, "writing %zu bytes to %s gives %lld", size, n->path,
          (long long)wrote);
    if (wrote > 0) {
        size_t at = flags & O_APPEND ? n->size : 0;
        if (at + size > n->size) {
            n->data = krealloc(n->data, at + size);
            n->size = at + size;
        }
        memcpy(n->data + at, data, size);
    }
    kfree(data);
    vfs_close(fd);
    check_node(n);
    return wrote < 0 ? (int)wrote : 0;
}

// Names of every kind; `number` makes them different.
static void make_name(struct rng *r, char *out, size_t size, unsigned number) {
    switch (below(r, 8)) {
    case 0: ksnprintf(out, size, "FILE%u.TXT", number); break;
    case 1: ksnprintf(out, size, "f%u.c", number); break;
    case 2: ksnprintf(out, size, "%u", number); break;
    case 3: ksnprintf(out, size, "A name with spaces, too long for 8.3 (%u).html", number); break;
    case 4: ksnprintf(out, size, "archive.%u.tar.gz", number); break;
    case 5: ksnprintf(out, size, ".hidden+[%u]", number); break;
    case 6: ksnprintf(out, size, "Ünï – 日本 %u.txt", number); break; // mtools stops at a surrogate pair
    default: // exactly VFS_NAME_MAX bytes
        ksnprintf(out, size, "%u-abcdefghijklmnopqrstuvwxyz-abcdefghijklmnopqrstuvwxyz-abcdefghijkl", number);
        out[VFS_NAME_MAX] = '\0';
    }
}

// A new path in a random directory, or in `dir`.
static void make_path(struct rng *r, char *out, size_t size, const char *dir) {
    static unsigned number;
    char name[128];
    make_name(r, name, sizeof name, ++number);
    if (dir == NULL) {
        dir = "";
        const struct node *n = node_count ? &nodes[below(r, node_count)] : NULL;
        if (n && n->dir && strlen(n->path) < 120) dir = n->path;
    }
    ksnprintf(out, size, "%s/%s", dir, name);
}

static size_t random_size(struct rng *r) {
    return one_in(r, 10) ? below(r, 40000) : one_in(r, 8) ? 512 * below(r, 9) : below(r, 2500);
}

// ---------------------------------------------------------------------------
// The stress run
// ---------------------------------------------------------------------------

static void change_something(struct rng *r) {
    char path[VFS_PATH_MAX + 1];
    unsigned what = (unsigned)below(r, 100);
    if (what < 35 || node_count == 0) {
        if (node_count >= 200) what = 99; // enough: delete one
        else {
            make_path(r, path, sizeof path, NULL);
            bool dir = one_in(r, 6);
            if (add_node(path, dir) == 0 && !dir) write_node(r, &nodes[node_count - 1], random_size(r), 0);
            return;
        }
    }
    size_t i = below(r, node_count);
    struct node *n = &nodes[i];
    if (what >= 75) {
        if (n->dir && has_children(n)) {
            int err = vfs_unlink(full_path(n->path));
            CHECK(err == -ENOTEMPTY, "deleting %s, which isn't empty: %s", n->path, strerror(err));
            return;
        }
        memcpy(path, n->path, sizeof path);
        bool dir = n->dir;
        remove_node(i);
        if (one_in(r, 2)) add_node(path, dir); // the same name again, in the entries just freed
        return;
    }
    if (n->dir) return;
    if (what < 55) write_node(r, n, random_size(r), O_APPEND);
    else if (what < 65) write_node(r, n, random_size(r), 0);
    else if (write_node(r, n, random_size(r), O_TRUNC) == 0) write_node(r, n, random_size(r), O_APPEND);
}

// Append to files until not a byte fits, make room, and use it again.
static void fill_volume(struct rng *r) {
    for (int round = 0; round < 3; round++) {
        char path[VFS_PATH_MAX + 1];
        bool full = false;
        while (!full) {
            ksnprintf(path, sizeof path, "/big %d-%zu", round, node_count);
            if (add_node(path, false)) break;
            for (size_t size = (size_t)1 << 20; size;) {
                if (write_node(r, &nodes[node_count - 1], size, O_APPEND)) size /= 2, full = true;
                else if (nodes[node_count - 1].size >= (size_t)8 << 20) break;
            }
        }
        // Nothing fits in a new file, and every other file is still whole.
        ksnprintf(path, sizeof path, "/one more %d", round);
        if (add_node(path, false) == 0) {
            struct node *n = &nodes[node_count - 1];
            CHECK(write_node(r, n, 1, 0) == -ENOSPC, "a byte fits on a full volume");
        }
        check_all();
        if (round == 2) break; // leave it full
        for (size_t i = node_count; i-- > 0;)
            if (!nodes[i].dir && one_in(r, 2)) remove_node(i);
        for (int i = 0; i < 100; i++) change_something(r);
    }
}

// Files in the root directory until it takes no more (it has a fixed size on
// FAT12 and FAT16), then in the entries of deleted ones.
static void fill_root(struct rng *r) {
    char path[VFS_PATH_MAX + 1];
    for (int round = 0; round < 3; round++) {
        while (node_count < 1000) {
            make_path(r, path, sizeof path, "");
            if (add_node(path, one_in(r, 20))) break;
        }
        // The last few entries may still hold a file with a short name.
        while (node_count < 1000) {
            ksnprintf(path, sizeof path, "/S%d%zu", round, node_count);
            if (add_node(path, false)) break;
        }
        check_all();
        if (round == 2) break; // leave it full
        for (size_t i = node_count; i-- > 0;)
            if (one_in(r, 3)) remove_node(i);
    }
}

static void write_tree(const char *tree) {
    char path[1024];
    host_mkdir(tree);
    for (unsigned depth = 1, more = 1; more; depth++) { // directories above what is in them
        more = 0;
        for (size_t i = 0; i < node_count; i++) {
            unsigned slashes = 0;
            for (const char *p = nodes[i].path; *p; p++) slashes += *p == '/';
            more |= slashes > depth;
            if (slashes != depth) continue;
            ksnprintf(path, sizeof path, "%s%s", tree, nodes[i].path);
            if (nodes[i].dir) host_mkdir(path);
            else host_write_file(path, nodes[i].data, nodes[i].size);
        }
    }
}

bool test_fat_stress(const char *path, const char *mode, const char *tree) {
    mount_good_image(path);
    struct rng r = {.state = image_size + (unsigned char)mode[0]};
    bool full = strcmp(mode, "full") == 0, root = strcmp(mode, "root") == 0;
    CHECK(full || root || strcmp(mode, "mixed") == 0, "no such mode: %s", mode);
    if (root) fill_root(&r);
    for (int i = 0; !root && i < 3000; i++) {
        change_something(&r);
        if (i % 500 == 0) check_all();
    }
    if (full) fill_volume(&r);
    check_all();
    host_write_file(path, image, image_size);
    write_tree(tree);
    return true;
}

// A few small files and directories, for the damaged volumes: nearly every
// sector in use then says where something is.
bool test_fat_seed(const char *path) {
    mount_good_image(path);
    struct rng r = {.state = 1};
    static const char *const dirs[] = {"/docs", "/docs/A directory with a long name", "/docs/x", "/docs/x/y"};
    for (int i = 0; i < 4; i++) CHECK(add_node(dirs[i], true) == 0, "the volume is too small");
    for (int i = 0; i < 24; i++) {
        char file[VFS_PATH_MAX + 1];
        make_path(&r, file, sizeof file, i % 5 ? dirs[i % 5 - 1] : "");
        CHECK(add_node(file, false) == 0, "the volume is too small");
        CHECK(write_node(&r, &nodes[node_count - 1], i % 6 == 0 ? 3000 : 40, 0) == 0, "the volume is too small");
    }
    host_write_file(path, image, image_size);
    return true;
}

// ---------------------------------------------------------------------------
// Copying a volume out
// ---------------------------------------------------------------------------

static void copy_dir(const char *from, const char *to) {
    host_mkdir(to);
    int fd = vfs_open(from, O_RDONLY);
    CHECK(fd >= 0, "open %s: %s", from, strerror(fd));
    struct vfs_dirent e;
    int more;
    while ((more = vfs_readdir(fd, &e)) == 1) {
        char src[VFS_PATH_MAX + 1], dst[1024];
        ksnprintf(src, sizeof src, "%s/%s", from, e.name);
        ksnprintf(dst, sizeof dst, "%s/%s", to, e.name);
        if (e.type == VNODE_DIR) {
            copy_dir(src, dst);
            continue;
        }
        struct vfs_stat st;
        CHECK(vfs_stat(src, &st) == 0, "stat %s", src);
        int file = vfs_open(src, O_RDONLY);
        CHECK(file >= 0, "open %s: %s", src, strerror(file));
        uint8_t *data = kmalloc(st.size + 1);
        int64_t got = vfs_read(file, data, st.size + 1);
        CHECK(got == (int64_t)st.size, "reading %s gives %lld", src, (long long)got);
        host_write_file(dst, data, st.size);
        kfree(data);
        vfs_close(file);
    }
    CHECK(more == 0, "reading the directory %s: %s", from, strerror(more));
    vfs_close(fd);
}

bool test_fat_tree(const char *path, const char *tree) {
    mount_good_image(path);
    copy_dir("/mnt/sda", tree);
    return true;
}

// ---------------------------------------------------------------------------
// Damaged volumes
// ---------------------------------------------------------------------------

static uint32_t *used_sectors; // that aren't all zeroes
static size_t used_count;

static void find_used_sectors(void) {
    used_sectors = host_alloc(disk.sector_count * sizeof *used_sectors);
    for (uint64_t s = 0; s < disk.sector_count; s++) {
        const uint8_t *p = image + s * disk.sector_size;
        for (uint32_t i = 0; i < disk.sector_size; i++) {
            if (p[i] == 0) continue;
            used_sectors[used_count++] = (uint32_t)s;
            break;
        }
    }
}

// Files and directories found on the volume.
static char found[60][VFS_PATH_MAX + 1];
static bool found_dir[60];
static size_t found_count;

static void check_error(const char *what, const char *path, int64_t err) {
    CHECK(err >= -EHOSTUNREACH && err < 0, "%s %s gives %lld", what, path, (long long)err);
}

// Read all there is, as far as it is of a reasonable size. A damaged
// directory can contain itself.
static void explore(const char *dir, int depth) {
    int fd = vfs_open(dir, O_RDONLY);
    if (fd < 0) {
        check_error("open", dir, fd);
        return;
    }
    struct vfs_dirent e;
    for (int i = 0; i < 40 && vfs_readdir(fd, &e) == 1; i++) {
        size_t len = 0;
        while (len < sizeof e.name && e.name[len]) len++;
        CHECK(len < sizeof e.name, "a name in %s does not end", dir);
        char path[VFS_PATH_MAX + 1];
        if ((size_t)ksnprintf(path, sizeof path, "%s/%s", dir, e.name) >= sizeof path) continue;
        if (found_count < 60) {
            found_dir[found_count] = e.type == VNODE_DIR;
            memcpy(found[found_count++], path, sizeof path);
        }
        struct vfs_stat st;
        int err = vfs_stat(path, &st);
        if (err) check_error("stat", path, err);
        if (e.type == VNODE_DIR) {
            if (depth < 5 && found_count < 60) explore(path, depth + 1);
            continue;
        }
        int file = vfs_open(path, O_RDONLY);
        if (file < 0) { // a name with a slash in it, say
            check_error("open", path, file);
            continue;
        }
        size_t chunk = i % 2 ? 4096 : 333;
        uint8_t *buf = kmalloc(chunk);
        for (int k = 0; k < 50; k++) {
            int64_t got = vfs_read(file, buf, chunk);
            CHECK(got <= (int64_t)chunk, "reading %s gives %lld", path, (long long)got);
            if (got < 0) check_error("read", path, got);
            if (got <= 0) break;
        }
        kfree(buf);
        vfs_close(file);
    }
    vfs_close(fd);
}

static void try_changes(struct rng *r) {
    for (int i = 0; i < 25; i++) {
        size_t k = found_count ? below(r, found_count) : 0;
        const char *old = found_count ? found[k] : "/mnt/sda";
        bool dir = found_count ? found_dir[k] : true;
        char path[VFS_PATH_MAX + 1], name[128];
        memcpy(path, old, strlen(old) + 1);
        if (dir) {
            make_name(r, name, sizeof name, (unsigned)i);
            if ((size_t)ksnprintf(path, sizeof path, "%s/%s", old, name) >= sizeof path) continue;
        }
        if (one_in(r, 5)) {
            int err = vfs_unlink(old);
            if (err) check_error("unlink", old, err);
        } else if (dir && one_in(r, 3)) {
            int err = vfs_mkdir(path);
            if (err) check_error("mkdir", path, err);
        } else {
            int flags = one_in(r, 3) ? O_TRUNC : one_in(r, 2) ? O_APPEND : 0;
            int fd = vfs_open(path, O_WRONLY | O_CREAT | flags);
            if (fd < 0) {
                check_error("open", path, fd);
                continue;
            }
            size_t size = 1 + below(r, 5000);
            uint8_t *data = random_bytes(r, size);
            int64_t wrote = vfs_write(fd, data, size);
            if (wrote != (int64_t)size) check_error("write", path, wrote);
            kfree(data);
            vfs_close(fd);
        }
    }
}

static void damaged_volume(uint64_t number) {
    struct rng r = {.state = number};
    uint32_t ss = disk.sector_size;
    char line[128];
    if (number % 8 == 0) { // cut short, and nothing else
        disk.sector_count = below(&r, disk.sector_count);
        uint8_t *cut = host_alloc(disk.sector_count * ss + 1);
        memcpy(cut, image, disk.sector_count * ss);
        image = cut;
        mount_disk(line, sizeof line);
        struct vfs_stat st;
        CHECK(vfs_stat("/mnt/sda", &st) == -ENOENT, "a volume cut to %llu sectors was mounted",
              (unsigned long long)disk.sector_count);
        return;
    }
    if (number % 8 == 1) { // sectors the disk can't read
        bad_first = used_sectors[below(&r, used_count)];
        bad_count = 1 + below(&r, 4);
    } else {
        for (uint64_t n = 1 + below(&r, 6); n; n--) {
            uint64_t s = used_sectors[below(&r, used_count)];
            if (one_in(&r, 4)) damage(&r, image, 90); // the boot sector's fields
            else if (one_in(&r, 3)) damage(&r, image + (uint64_t)used_sectors[1 + below(&r, 3)] * ss, 64); // the FAT
            else damage(&r, image + s * ss, ss);
        }
    }
    bool ok = mount_disk(line, sizeof line);
    CHECK(ok || line[0], "the volume was refused without a reason");
    host_cmd_mount(1, (char *[]){"mount"});
    explore("/mnt/sda", 0);
    try_changes(&r);
    found_count = 0;
    explore("/mnt/sda", 0);
}

bool test_fat_damaged(const char *path, unsigned first, unsigned count) {
    load_image(path);
    find_used_sectors();
    return host_cases("damaged FAT volumes", first, count, damaged_volume);
}
