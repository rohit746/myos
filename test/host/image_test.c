// Damaged partition tables, initramfs archives and ELF executables. See
// host.h.

#include <block.h>
#include <crc32.h>
#include <elf.h>
#include <errno.h>
#include <host.h>
#include <initramfs.h>
#include <kheap.h>
#include <kprintf.h>
#include <memory.h>
#include <string.h>
#include <vfs.h>
#include <vmm.h>

// SplitMix64.
uint64_t rnd(struct rng *r) {
    uint64_t z = r->state += 0x9e3779b97f4a7c15ull;
    z = (z ^ z >> 30) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ z >> 27) * 0x94d049bb133111ebull;
    return z ^ z >> 31;
}

void damage(struct rng *r, uint8_t *p, size_t len) {
    static const uint32_t edges[] = {0, 1, 2, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff};
    if (len == 0) return;
    size_t at = below(r, len), size = one_in(r, 2) ? 4 : 2;
    uint32_t v = one_in(r, 4) ? (uint32_t)rnd(r) : edges[below(r, sizeof edges / sizeof edges[0])];
    switch (below(r, 3)) {
    case 0: p[at] ^= (uint8_t)(1u << below(r, 8)); break;
    case 1: p[at] = (uint8_t)rnd(r); break;
    default: // a field, where one would be aligned
        at -= at % size;
        if (at + size <= len) memcpy(p + at, &v, size);
    }
}

static void put_le(uint8_t *p, uint64_t v, unsigned bytes) {
    for (unsigned i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static uint64_t get_le(const uint8_t *p, unsigned bytes) {
    uint64_t v = 0;
    for (unsigned i = 0; i < bytes; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

// ---------------------------------------------------------------------------
// Partition tables
// ---------------------------------------------------------------------------

#define SECTORS 256

static uint8_t *image;
static struct block_device disk = {.name = "sda", .model = "image", .where = "host", .sector_count = SECTORS};

static int image_read(struct block_device *dev, uint64_t lba, uint32_t count, void *buf) {
    memcpy(buf, image + lba * dev->sector_size, (size_t)count * dev->sector_size);
    return 0;
}

static int image_write(struct block_device *dev, uint64_t lba, uint32_t count, const void *buf) {
    memcpy(image + lba * dev->sector_size, buf, (size_t)count * dev->sector_size);
    return 0;
}

static const struct block_ops image_ops = {.read = image_read, .write = image_write};

static uint8_t *sector(uint64_t lba) { return image + lba * disk.sector_size; }

static void mbr_entry(uint64_t lba, int i, uint8_t type, uint32_t first, uint32_t count) {
    uint8_t *e = sector(lba) + 446 + i * 16;
    e[4] = type;
    put_le(e + 8, first, 4);
    put_le(e + 12, count, 4);
    sector(lba)[510] = 0x55;
    sector(lba)[511] = 0xaa;
}

// An extended partition of three logical ones, in 40 sectors.
static void extended(uint32_t at) {
    for (uint32_t i = 0; i < 3; i++) {
        mbr_entry(at + i * 10, 0, 0x83, 1, 9);
        if (i < 2) mbr_entry(at + i * 10, 1, 0x05, (i + 1) * 10, 10);
    }
}

// The CRCs a GPT with these contents has, as far as its header makes sense.
static void fix_gpt(void) {
    uint8_t *h = sector(1);
    uint64_t lba = get_le(h + 72, 8), bytes = get_le(h + 80, 4) * get_le(h + 84, 4);
    if (lba < SECTORS && bytes <= (SECTORS - lba) * disk.sector_size) put_le(h + 88, crc32(0, sector(lba), bytes), 4);
    uint64_t size = get_le(h + 12, 4);
    put_le(h + 16, 0, 4);
    if (size <= disk.sector_size) put_le(h + 16, crc32(0, h, size), 4);
}

enum layout { MBR, MBR_TWO_EXTENDED, GPT, LAYOUTS };
static const size_t partitions_in[LAYOUTS] = {5, 7, 3}; // extended partitions don't count

static void make_table(enum layout layout) {
    if (layout == GPT) {
        mbr_entry(0, 0, 0xee, 1, SECTORS - 1);
        uint8_t *h = sector(1);
        memcpy(h, "EFI PART", 8);
        put_le(h + 8, 0x10000, 4);
        put_le(h + 12, 92, 4);
        put_le(h + 24, 1, 8);
        put_le(h + 72, 2, 8);
        put_le(h + 80, 128, 4);
        put_le(h + 84, 128, 4);
        static const uint8_t efi[16] = {0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
                                        0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b};
        for (int i = 0; i < 3; i++) {
            uint8_t *e = sector(2) + i * 128;
            memcpy(e, efi, 16);
            e[0] += (uint8_t)i; // the others are of no known type
            put_le(e + 32, 40 + (uint64_t)i * 50, 8);
            put_le(e + 40, 40 + (uint64_t)i * 50 + 49, 8);
            for (int k = 0; i == 1 && k < 36; k++) e[56 + k * 2] = 'x'; // the longest name there is
        }
        fix_gpt();
        return;
    }
    mbr_entry(0, 0, 0x06, 40, 20);
    mbr_entry(0, 1, 0x05, 60, 40);
    extended(60);
    if (layout == MBR_TWO_EXTENDED) {
        mbr_entry(0, 2, 0x0f, 100, 40);
        extended(100);
    } else {
        mbr_entry(0, 2, 0x83, 100, 40);
    }
}

// Every partition lies on the disk, and can be read to its end.
static void check_partitions(void) {
    uint8_t *buf = kmalloc(disk.sector_size);
    for (size_t i = 1; i < block_device_count(); i++) {
        struct block_device *p = block_device(i);
        uint64_t n = p->sector_count;
        CHECK(p->parent == &disk && n && p->start < disk.sector_count && n <= disk.sector_count - p->start,
              "%s is not on its disk", p->name);
        CHECK(strlen(p->name) < sizeof p->name && strlen(p->model) < sizeof p->model, "a name goes on too long");
        CHECK(block_read(p, 0, 1, buf) == 0 && block_read(p, n - 1, 1, buf) == 0, "%s can't be read", p->name);
        CHECK(memcmp(buf, sector(p->start + n - 1), disk.sector_size) == 0, "%s reads the wrong sector", p->name);
        CHECK(bcache_read(p, n - 1, 1, buf) == 0 && bcache_read(p, n, 1, buf) == -EINVAL, "%s through the cache",
              p->name);
        CHECK(block_read(p, n, 1, buf) == -EINVAL && block_read(p, n - 1, 2, buf) == -EINVAL,
              "%s goes on after its end", p->name);
    }
    kfree(buf);
}

static void damaged_partitions(uint64_t number) {
    struct rng r = {.state = number};
    enum layout layout = (enum layout)(number % LAYOUTS);
    disk.sector_size = number / LAYOUTS % 4 == 3 ? 4096 : 512;
    disk.ops = &image_ops;
    image = kcalloc(SECTORS, disk.sector_size);
    make_table(layout);

    enum { INTACT, CUT, ONE_BIT, DAMAGED } how = number < 2 * 4 * LAYOUTS ? INTACT : 1 + (number / LAYOUTS) % 8;
    if (how > DAMAGED) how = DAMAGED;
    if (how == ONE_BIT && layout != GPT) how = DAMAGED; // an MBR has no checksum to tell
    if (how == CUT) {
        disk.sector_count = 1 + below(&r, SECTORS - 1);
        image = krealloc(image, disk.sector_count * disk.sector_size);
    } else if (how == ONE_BIT) {
        uint8_t *p = one_in(&r, 2) ? sector(1) + below(&r, 92) : sector(2) + below(&r, 128 * 128);
        *p ^= (uint8_t)(1u << below(&r, 8));
    } else if (how == DAMAGED) {
        for (uint64_t n = 1 + below(&r, 4); n; n--) {
            if (layout != GPT) damage(&r, sector(one_in(&r, 2) ? 0 : 60 + 10 * below(&r, 7)) + 446, 66);
            else if (one_in(&r, 8)) damage(&r, sector(0) + 446, 66);
            else if (one_in(&r, 2)) damage(&r, sector(1), 92);
            else damage(&r, sector(2), 3 * 128);
        }
        if (layout == GPT) fix_gpt();
    }

    char line[128];
    vfs_init();
    block_register(&disk);
    bool ok = partition_scan(line, sizeof line);
    size_t found = block_device_count() - 1;
    if (how == INTACT)
        CHECK(ok && found == partitions_in[layout], "%zu partitions found instead of %zu: %s", found,
              partitions_in[layout], line);
    if (how == ONE_BIT) CHECK(!ok && found == 0, "a GPT with one wrong bit was taken");
    CHECK(ok || line[0], "the table was refused without a reason");
    check_partitions();
    fat_mount_all(line, sizeof line);
}

bool test_partitions(unsigned first, unsigned count) {
    return host_cases("damaged partition tables", first, count, damaged_partitions);
}

// ---------------------------------------------------------------------------
// The initramfs
// ---------------------------------------------------------------------------

#define TAR_BLOCK 512
#define TAR_MAX   (64 * TAR_BLOCK)

static size_t tar_headers[16], tar_header_count;

static void octal(uint8_t *field, size_t digits, uint64_t v) {
    for (size_t i = digits; i-- > 0; v >>= 3) field[i] = (uint8_t)('0' + (v & 7));
}

static void fix_tar_checksum(uint8_t *h) {
    uint64_t sum = 0;
    memset(h + 148, ' ', 8);
    for (int i = 0; i < TAR_BLOCK; i++) sum += h[i];
    octal(h + 148, 6, sum);
    h[154] = '\0';
}

static size_t tar_add(uint8_t *tar, size_t at, const char *prefix, const char *name, char type, size_t size) {
    uint8_t *h = tar + at;
    tar_headers[tar_header_count++] = at;
    memcpy(h, name, strlen(name)); // no NUL after a name of 100 characters
    memcpy(h + 345, prefix, strlen(prefix));
    octal(h + 100, 7, 0644);
    octal(h + 124, 11, size);
    h[156] = (uint8_t)type;
    memcpy(h + 257, "ustar\0" "00", 8);
    fix_tar_checksum(h);
    for (size_t i = 0; i < size; i++) h[TAR_BLOCK + i] = (uint8_t)('a' + i % 26);
    return at + TAR_BLOCK + ALIGN_UP(size, TAR_BLOCK);
}

static void damaged_initramfs(uint64_t number) {
    struct rng r = {.state = number};
    static uint8_t tar[TAR_MAX];
    static const char name100[] = "0123456789012345678901234567890123456789/0123456789012345678901234567890123456789/"
                                  "012345678901234567"; // fills its field
    _Static_assert(sizeof name100 == 101, "a name of 100 characters");
    size_t size = tar_add(tar, 0, "", "bin", '5', 0);
    size = tar_add(tar, size, "", "bin/sh", '0', 2000);
    size = tar_add(tar, size, "", "etc/motd", '0', 512);
    size = tar_add(tar, size, "a/prefix", name100, '0', 10);
    size = tar_add(tar, size, "", "bin/link", '2', 0);
    size = tar_add(tar, size, "", "etc/empty", '0', 0);
    size_t end = size; // of the last entry
    size += 2 * TAR_BLOCK;

    unsigned how = number == 0 ? 0 : 1 + number % 4; // 0: intact, 1: cut short, else damaged
    if (how == 1) size = below(&r, end + TAR_BLOCK); // before the first of the two zero blocks ends
    for (uint64_t n = how > 1 ? 1 + below(&r, 4) : 0; n; n--) {
        uint8_t *h = tar + tar_headers[below(&r, tar_header_count)];
        if (one_in(&r, 2)) damage(&r, h + 124, 12); // the size
        else if (one_in(&r, 2)) damage(&r, h, TAR_BLOCK);
        else memset(h + (one_in(&r, 2) ? 0 : 345), 'x', one_in(&r, 2) ? 100 : 155); // names that fill their fields
        if (!one_in(&r, 5)) fix_tar_checksum(h);
    }

    uint8_t *exact = kmalloc(size); // NULL for 0 bytes
    if (size) memcpy(exact, tar, size);
    char line[400];
    vfs_init();
    bool ok = initramfs_unpack(exact, size, line, sizeof line);
    CHECK(line[0], "nothing to say about the archive");
    if (how == 1) CHECK(!ok, "an archive cut to %zu of its %zu bytes was taken: %s", size, end + 2 * TAR_BLOCK, line);
    if (how != 0) return;
    struct vfs_stat st;
    CHECK(ok, "%s", line);
    CHECK(vfs_stat("/bin/sh", &st) == 0 && st.size == 2000, "/bin/sh is not as it was packed");
    char path[128];
    ksnprintf(path, sizeof path, "/a/prefix/%s", name100);
    CHECK(vfs_stat(path, &st) == 0 && st.size == 10, "%s is not as it was packed", path);
}

bool test_initramfs(unsigned first, unsigned count) {
    return host_cases("damaged initramfs archives", first, count, damaged_initramfs);
}

// ---------------------------------------------------------------------------
// ELF executables
// ---------------------------------------------------------------------------

#define ELF_FILE_SIZE 6000 // the last segment ends with the file

static void make_elf(uint8_t *file) {
    Elf64_Ehdr h = {.e_ident = {0x7f, 'E', 'L', 'F', ELFCLASS64, ELFDATA2LSB, EV_CURRENT},
                    .e_type = ET_EXEC,
                    .e_machine = EM_X86_64,
                    .e_version = EV_CURRENT,
                    .e_entry = 0x400200,
                    .e_phoff = sizeof(Elf64_Ehdr),
                    .e_ehsize = sizeof(Elf64_Ehdr),
                    .e_phentsize = sizeof(Elf64_Phdr),
                    .e_phnum = 3};
    Elf64_Phdr ph[3] = {
        {.p_type = PT_LOAD, .p_flags = PF_R | PF_X, .p_vaddr = 0x400000, .p_filesz = 5000, .p_memsz = 5000},
        {.p_type = PT_LOAD, .p_flags = PF_R | PF_W, .p_offset = 5000, .p_vaddr = 0x403388, .p_filesz = 1000,
         .p_memsz = 9000},
        {.p_type = 0x6474e551, .p_flags = PF_R | PF_W}, // PT_GNU_STACK: not for this loader
    };
    for (size_t i = 0; i < ELF_FILE_SIZE; i++) file[i] = (uint8_t)(i * 7 + 1);
    memcpy(file, &h, sizeof h);
    memcpy(file + sizeof h, ph, sizeof ph);
}

static void damaged_elf(uint64_t number) {
    struct rng r = {.state = number};
    uint8_t *file = kmalloc(ELF_FILE_SIZE);
    make_elf(file);
    size_t size = ELF_FILE_SIZE;
    unsigned how = number == 0 ? 0 : 1 + number % 4; // 0: intact, 1: cut short, else damaged
    if (how == 1) {
        size = below(&r, one_in(&r, 2) ? 300 : ELF_FILE_SIZE);
        file = size ? krealloc(file, size) : NULL;
    }
    for (uint64_t n = how > 1 ? 1 + below(&r, 4) : 0; n; n--)
        damage(&r, file, sizeof(Elf64_Ehdr) + 3 * sizeof(Elf64_Phdr));

    struct vmm_space space = {0};
    struct elf_info info;
    int err = elf_load(&space, file, size, &info);
    CHECK(err == 0 || err == -ENOEXEC || err == -ENOMEM, "elf_load gives %d", err);
    if (how == 1) CHECK(err == -ENOEXEC, "a program cut to %zu bytes was taken", size);
    if (how == 0) {
        CHECK(err == 0 && info.entry == 0x400200 && info.phdr == 0x400000 + sizeof(Elf64_Ehdr), "not loaded");
        for (uint64_t at = 0; at < 9000; at++) {
            uint64_t phys;
            CHECK(vmm_virt_to_phys(&space, 0x403388 + at, &phys), "a byte of .data or .bss is missing");
            uint8_t want = at < 1000 ? file[5000 + at] : 0;
            CHECK(*(uint8_t *)phys_to_virt(phys) == want, "byte %zu of .data is wrong", (size_t)at);
        }
    }
    size_t pages = host_space_free(&space);
    if (how == 0) CHECK(pages == 5, "%zu pages mapped instead of 5", pages);
    kfree(file);
}

bool test_elf(unsigned first, unsigned count) { return host_cases("damaged ELF files", first, count, damaged_elf); }
