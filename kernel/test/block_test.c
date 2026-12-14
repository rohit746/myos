// The disk drivers, end to end through the block layer (block.c), on the
// scratch disks scripts/ktest.sh gives QEMU: one on an AHCI controller and
// one on an NVMe controller (block.h describes their contents). A long read
// that takes several commands, then a write, read back with a sector on
// either side that must be untouched. ktest.sh checks the image files again
// once QEMU is gone.

#include <block.h>
#include <errno.h>
#include <kheap.h>
#include <ktest.h>
#include <string.h>

static uint32_t test_word(uint64_t sector, unsigned i) { return (uint32_t)(sector * 128 + i); }

// The first sector of `count` sectors at `lba` in `buf` that doesn't hold
// the test pattern (inverted with `inverted`), or -1.
static int64_t check_pattern(const uint8_t *buf, uint64_t lba, uint32_t count, uint32_t sector_size, bool inverted) {
    for (uint32_t s = 0; s < count; s++) {
        const uint8_t *sec = buf + (uint64_t)s * sector_size;
        for (unsigned i = 0; i < 128; i++) {
            uint32_t w;
            memcpy(&w, sec + i * 4, 4);
            uint32_t want = test_word(lba + s, i);
            if (w != (inverted ? ~want : want)) return (int64_t)(lba + s);
        }
    }
    return -1;
}

static bool starts_with(const char *s, const char *prefix) {
    while (*prefix)
        if (*s++ != *prefix++) return false;
    return true;
}

// The scratch disk (BLOCK_TEST_MAGIC in sector 0) whose `where` starts with
// `driver`, or NULL.
static struct block_device *find_scratch(const char *driver) {
    for (size_t i = 0; i < block_device_count(); i++) {
        struct block_device *d = block_device(i);
        if (d->sector_size < 512 || !starts_with(d->where, driver)) continue;
        uint8_t *first = kmalloc(d->sector_size);
        if (first == NULL) return NULL;
        bool scratch = block_read(d, 0, 1, first) == 0 &&
                       memcmp(first, BLOCK_TEST_MAGIC, sizeof BLOCK_TEST_MAGIC - 1) == 0;
        kfree(first);
        if (scratch) return d;
    }
    return NULL;
}

static void scratch_test(struct ktest_state *ktest_state_, const char *driver) {
    struct block_device *d = find_scratch(driver);
    if (d == NULL) {
        KFAIL("no %s scratch disk (scripts/ktest.sh gives QEMU one)", driver);
        return;
    }
    uint32_t ss = d->sector_size;
    KASSERT(d->sector_count >= BLOCK_TEST_WRITE_LBA + BLOCK_TEST_WRITE_COUNT + 1);
    uint8_t *buf = kmalloc((uint64_t)BLOCK_TEST_READ_COUNT * ss);
    KASSERT(buf != NULL);
    int64_t bad;

    // A long read, which takes several commands.
    int err = block_read(d, 1, BLOCK_TEST_READ_COUNT, buf);
    if (err) {
        KFAIL("reading %s sectors 1-%d: %s", d->name, BLOCK_TEST_READ_COUNT, strerror(err));
        goto out;
    }
    if ((bad = check_pattern(buf, 1, BLOCK_TEST_READ_COUNT, ss, false)) >= 0)
        KFAIL("%s sector %ld does not hold what the test disk has there", d->name, bad);

    // Write the inverted pattern, then read it back with a sector of the
    // original pattern on either side.
    uint64_t lba = BLOCK_TEST_WRITE_LBA;
    for (uint32_t s = 0; s < BLOCK_TEST_WRITE_COUNT; s++)
        for (unsigned i = 0; i < 128; i++) {
            uint32_t w = ~test_word(lba + s, i);
            memcpy(buf + (uint64_t)s * ss + i * 4, &w, 4);
        }
    if ((err = block_write(d, lba, BLOCK_TEST_WRITE_COUNT, buf))) {
        KFAIL("writing %s sectors %lu-%lu: %s", d->name, lba, lba + BLOCK_TEST_WRITE_COUNT - 1, strerror(err));
        goto out;
    }
    memset(buf, 0, (uint64_t)(BLOCK_TEST_WRITE_COUNT + 2) * ss);
    if ((err = block_read(d, lba - 1, BLOCK_TEST_WRITE_COUNT + 2, buf))) {
        KFAIL("reading back %s sectors %lu-%lu: %s", d->name, lba - 1, lba + BLOCK_TEST_WRITE_COUNT, strerror(err));
        goto out;
    }
    if ((bad = check_pattern(buf + ss, lba, BLOCK_TEST_WRITE_COUNT, ss, true)) >= 0 ||
        (bad = check_pattern(buf, lba - 1, 1, ss, false)) >= 0 ||
        (bad = check_pattern(buf + (uint64_t)(BLOCK_TEST_WRITE_COUNT + 1) * ss, lba + BLOCK_TEST_WRITE_COUNT, 1, ss,
                             false)) >= 0)
        KFAIL("%s sector %ld reads back wrong after the write", d->name, bad);
out:
    kfree(buf);
}

KTEST(ahci_scratch_disk_read_write) { scratch_test(ktest_state_, "AHCI"); }

KTEST(nvme_scratch_disk_read_write) { scratch_test(ktest_state_, "NVMe"); }
