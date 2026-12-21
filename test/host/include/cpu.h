#pragma once
// In place of kernel/include/cpu.h: the machine may not be an x86, and a
// program can't use most of these instructions anyway.

#include <host.h>

static inline void cli(void) {}
static inline void pause(void) {}

// Only panic() ends up here.
__attribute__((noreturn)) static inline void halt_forever(void) { host_panicked(); }
