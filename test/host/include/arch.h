#pragma once
// In place of kernel/include/arch.h: what kprintf.c needs of it.

struct cpu_local {
    unsigned index;
};

static inline struct cpu_local *this_cpu(void) {
    static struct cpu_local cpu;
    return &cpu;
}
