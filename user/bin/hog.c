// hog: take all the memory the kernel will give, and write to every page.
// First a megabyte at a time, then single pages, each in a 2 MiB region of
// its own (a PROT_NONE mapping skips the rest), so that each one needs a new
// page table too and memory may run out on the table rather than the page.
// The kernel must refuse with ENOMEM (or kill hog) and carry on; once hog
// exits, its memory goes back. Exits 0 if mmap ended with ENOMEM.

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#define CHUNK  (1024 * 1024)
#define PAGE   4096
#define REGION (2 * 1024 * 1024) // what one page table maps

static void *map(size_t len, int prot) {
    return mmap(NULL, len, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

int main(void) {
    unsigned long chunks = 0, pages = 0;
    char *p;
    while ((p = map(CHUNK, PROT_READ | PROT_WRITE)) != MAP_FAILED) {
        for (int off = 0; off < CHUNK; off += PAGE) p[off] = (char)off;
        chunks++;
    }
    int err = errno;
    // mmap hands out addresses in order: after the PROT_NONE gap, the next
    // page starts a 2 MiB region that has no page table yet.
    if (err == ENOMEM) {
        while ((p = map(PAGE, PROT_READ | PROT_WRITE)) != MAP_FAILED) {
            p[0] = 1;
            pages++;
            if (map(REGION - PAGE, PROT_NONE) == MAP_FAILED) break;
        }
        err = errno;
    }
    printf("hog: mapped and touched %lu MiB and %lu pages, then mmap failed: %s\n", chunks, pages, strerror(err));
    return err == ENOMEM ? 0 : 1;
}
