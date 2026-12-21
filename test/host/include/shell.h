#pragma once
// In place of kernel/include/shell.h, whose command table needs the kernel's
// linker script: the tests call host_cmd_<name>.

#define SHELL_COMMAND(name, usage, help)           \
    static void cmd_##name(int argc, char **argv); \
    void (*const host_cmd_##name)(int argc, char **argv) = cmd_##name
