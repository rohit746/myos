# myos

A hobby operating system for x86-64 PCs, written from scratch in C and a little
assembly. It boots on real hardware through the [Limine](https://github.com/Limine-Bootloader/Limine)
bootloader, from UEFI or legacy BIOS.

## Build and run

Requirements (macOS, Homebrew): `clang` (Xcode), `brew install lld qemu xorriso mtools dosfstools`.
On Linux, install `clang lld qemu-system-x86 ovmf xorriso mtools dosfstools`
(mtools and dosfstools only for `make test` and `make test-host`, which build and
check FAT disks; `make test-host` also needs clang's sanitizers, `libclang-rt-dev`
on Debian and Ubuntu).

```sh
make            # build/myos.iso
make user       # just the user programs (user/), into build/user
make run        # boot in QEMU with UEFI; serial output goes to this terminal
make run-bios   # boot in QEMU with legacy BIOS
make debug      # QEMU waits for gdb: gdb build/kernel.elf -ex 'target remote :1234'
make test       # headless boot test under UEFI and BIOS, driving the shell, then reboot and poweroff, and /bin/hog on 64 MiB (what CI runs)
make test-crash # headless check that the crash screen and `panic` work
make test-kernel # build a kernel with its unit tests (kernel/test/) and run them headless, under UEFI and BIOS
make test-host  # the disk, archive, ELF and packet parsers as a program on this machine, under ASan and UBSan, fed damaged input
make test-net   # a script plays the LAN: the kernel must get an address by DHCP, answer ping, and survive a UDP flood
make crash-test # boot a kernel that page-faults on purpose, in a window
make compdb     # compile_commands.json for clangd/VS Code
```

## CI and releases

GitHub Actions ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)) runs on
every push to `main` and every pull request. It builds with `-Werror`, boots the
ISO in QEMU under UEFI and BIOS, checks the crash screen, runs the kernel's
unit tests, runs the disk and packet parsers on damaged input under
sanitizers, checks the network stack against a scripted LAN, and uploads the ISO, kernel and boot logs as a build artifact.

To publish a release, push a version tag:

```sh
git tag v0.1.0 && git push origin v0.1.0
```

CI then creates a GitHub Release with `myos-v0.1.0.iso`, the kernel ELF (for
`llvm-symbolizer`) and `SHA256SUMS`. The boot screen shows the version it was
built from (`git describe`).

A minor version is tagged on `main` when a milestone closes: `v0.2.0` for M10,
`v0.3.0` for the next one, and so on.

## Booting a real PC

1. `make usb DEV=/dev/diskN` (or download an ISO from Releases and write it
   with `scripts/write-usb.sh /dev/diskN myos-vX.Y.Z.iso`). Run `make usb` with no `DEV` first to list
   external disks; on macOS, `diskutil list` shows them too. **This erases
   the USB stick.**
2. In the target PC's firmware settings, **disable Secure Boot**. Limine
   isn't signed with Microsoft's keys.
3. Power on and open the one-time boot menu (usually F12, F11, F8 or Esc).
   Pick the USB drive (the "UEFI:" entry if both are listed).
4. Limine's menu appears for 3 seconds, then the kernel prints its boot log,
   starts `/bin/init`, which starts the shell, `/bin/sh`, and you get a
   `myos>` prompt. A PS/2 keyboard or a USB keyboard works (plugged in
   directly or through a hub, before boot or after); `lsusb` lists the USB
   devices. `help` lists the shell's commands. `lspci -n` prints
   the PCI devices in the same format as Linux's `lspci -n`, so the two can
   be compared line by line. `disk` lists the SATA and NVMe disks and their
   partitions (MBR or GPT), `disk read sda 0`
   prints a sector, and `disk test sda <sector>` writes one, reads it back
   and puts back what was there (try it on a scratch disk). Every FAT12,
   FAT16 or FAT32 partition is mounted on `/mnt/<partition>` (`mount` lists
   them), for example a PC's EFI system partition on `/mnt/nvme0n1p1`:
   `ls`, `cat`, `crc32`, `mkdir`, `rm`, and `echo text > file` or `>> file`
   work there, and writes go straight to the disk. USB sticks need a USB
   storage driver, which isn't written yet; `make test` reads the ISO's EFI
   partition by attaching the image as a SATA disk.

With an Intel Ethernet port (the I217, I218 and I219 most Intel desktops
and laptops have, or an 82574L) and a cable to a network with a DHCP
server, the boot log shows the address it got: `network: eth0
192.168.1.23/24 from DHCP server ...`, and the machine answers ping. `net`
shows the card, address, neighbours and connections; `ping example.com`,
`host example.com` and `fetch http://example.com/` (plain HTTP: there is no
TLS) reach the internet. Those Intel chips haven't been tried on real
hardware yet; Realtek cards have no driver. In QEMU, `make run` gives the
machine an 82574L on QEMU's user network, where the host is 10.0.2.2.

Most PCs have no serial port, so on real hardware everything shows on the
screen. If the machine crashes you get a red crash screen with the
exception, registers and a backtrace that names the functions
(`kmain+0x1a3`). Photograph it; to get from an address to a source line, use:

```sh
llvm-symbolizer --obj=build/kernel.elf 0xffffffff80001234
```

[docs/HARDWARE.md](docs/HARDWARE.md) lists the machines myos has been tried on
and the usual firmware gotchas. If you boot it on a PC, please file a
[hardware report](https://github.com/rohit746/myos/issues/new?template=hardware-report.yml).

## Layout

```
kernel/linker.ld        memory layout (kernel at 0xffffffff80000000)
kernel/src/entry.S      _start: first instruction the kernel runs
kernel/src/main.c       kmain + the requests that ask Limine for info
kernel/src/gdt.c        segment descriptors + TSS (stacks for interrupts), one of each per CPU, and per-CPU data through GS
kernel/src/idt.c        interrupt table, exception handling, crash screen
kernel/src/backtrace.c  symbolize() and backtraces, from the symbol table scripts/mksyms.py links in
kernel/src/isr.S        256 interrupt entry stubs
kernel/src/pmm.c        physical page allocator (bitmap)
kernel/src/vmm.c        the kernel's own page tables, vmm_map/vmm_unmap
kernel/src/acpi.c       ACPI tables: CPUs, I/O APICs, IRQ overrides, FADT, HPET, MCFG; \_S5 power off
kernel/src/apic.c       local APIC (x2APIC when available), I/O APIC, irq_register, MSI vectors; 8259 PICs masked
kernel/src/pci.c        PCI/PCIe: ECAM (or ports 0xcf8/0xcfc), bus scan through bridges, BARs, capabilities, MSI/MSI-X, driver table, lspci
kernel/src/ahci.c       AHCI (SATA) driver: BIOS/OS handoff, HBA reset, COMRESET, IDENTIFY, READ/WRITE DMA EXT, MSI completion
kernel/src/nvme.c       NVMe driver: controller reset and enable, admin and I/O queues, IDENTIFY, READ/WRITE with PRP lists, MSI-X completion
kernel/src/block.c      block devices: block_read/block_write for every disk driver, `disk`
kernel/src/bcache.c     block cache: recently used sectors in memory (LRU, write-through, read-ahead)
kernel/src/part.c       partition tables: GPT (CRC-checked) and MBR with logical partitions; each partition a block device
kernel/src/fat.c        FAT12/16/32: long names, read and write (create, append, truncate, delete), mounted on /mnt, `mount`
kernel/src/crc32.c      CRC-32 (GPT checksums, the `crc32` command)
kernel/src/time.c       timer calibration (HPET / PM timer / PIT), 1000 Hz tick, monotonic clock, sleep_ms
kernel/src/ps2.c        i8042 PS/2 controller, keyboard on IRQ 1, scancode set 1, LEDs
kernel/src/keyboard.c   key codes, modifiers, US keymap, key event queue
kernel/src/xhci.c       xHCI (USB) driver: BIOS handoff, rings, device enumeration, hubs, hot-plug, `lsusb`
kernel/src/usb_kbd.c    USB HID boot-protocol keyboards: reports to key events, key repeat, LEDs
kernel/src/e1000.c      Intel gigabit Ethernet (82540EM, 82574L, I217/I218/I219): reset, MAC address, rings, MSI or polling
kernel/src/net.c        network stack: interfaces, the net thread, Ethernet, ARP, IPv4, ICMP (answers ping), UDP, loopback, `net`
kernel/src/dhcp.c       DHCP client: address, gateway and DNS server for every card, lease renewal, /etc/resolv.conf
kernel/src/tcp.c        TCP connections out: handshake, retransmission, flow control, closing
kernel/src/socket.c     sockets as files: TCP, UDP and ping sockets, socket/connect/bind/sendto/recvfrom/setsockopt
kernel/src/shell.c      kernel shell: the command table (mem, ps, reboot, ...) /bin/sh runs, and a fallback shell
kernel/src/sched.c      kernel threads, round-robin preemptive scheduler on every CPU (one locked run queue), sleep, idle threads
kernel/src/smp.c        SMP: starts the other CPUs (Limine MP), TLB shootdowns over IPIs, stops every CPU on a panic
kernel/src/switch.S     switch_context: swaps kernel stacks between threads
kernel/src/sync.c       spinlocks, wait queues, mutexes, semaphores, condition variables, lock debug checks
kernel/src/vfs.c        VFS: vnodes with an operations table, path lookup, mounts, refcounted open files, open/read/write/readdir/stat/mkdir/unlink
kernel/src/tmpfs.c      tmpfs: files and directories in RAM (the root filesystem)
kernel/src/devfs.c      devfs on /dev: console (keys in, raw), null, zero
kernel/src/proc.c       user processes: own address spaces, ring 3, argv/envp/auxv, fd tables, spawn/waitpid with zombies and orphans, killed on a fault
kernel/src/elf.c        ELF64 loader for static executables: PT_LOAD segments with their permissions, .bss zeroed
kernel/src/syscall.c    syscall/sysret setup, SMEP/SMAP, the system calls (read, write, open, close, dup, dup2, mmap, spawn, wait4, exit, ...)
kernel/src/syscall.S    syscall entry (swapgs, kernel stack) and the first iretq to ring 3
kernel/src/user_programs.S  built-in ring-3 test programs (`user hello`, `user kread`, ...)
kernel/src/initramfs.c  unpacks the initramfs (a USTAR archive Limine loads as a module) into /
kernel/src/cpu.c        CPU identification (CPUID)
kernel/src/console.c    framebuffer text console: 8x16 font, ANSI escape codes, RAM shadow buffer
kernel/src/font.S      embeds the console font (a PSF2 file)
kernel/src/serial.c     COM1 serial output (QEMU / debugging)
kernel/src/kprintf.c    printf, snprintf, panic
kernel/src/klog.c       kernel log: a 64 KiB ring of everything kprintf printed
kernel/include/ktest.h  KTEST, KASSERT, KEXPECT_EQ: unit tests that run inside the kernel
kernel/test/            the unit tests and their runner, only built by `make test-kernel`: the page allocator, page tables,
                        heap, scheduler, locks, TLB shootdowns, PCI MSI/MSI-X on QEMU's edu and igb, the AHCI and NVMe
                        drivers on scratch disks, the VFS, the ELF loader and ring-3 programs, and more
test/host/              `make test-host`: the FAT, partition, VFS, initramfs, ELF and network code built for the host with ASan
                        and UBSan, over a small shim for the rest of the kernel (host.h says what is where)
user/                   user programs, built as static ELF executables and put in the initramfs's /bin
user/crt0.S             _start: hands the stack the kernel set up to __libc_start
user/linker.ld          user memory layout (programs at 0x400000)
user/libc/              tiny libc: syscall wrappers (files, spawn, waitpid, sockets), printf, string functions, malloc over mmap, getenv, getauxval, a DNS resolver (gethostbyname)
user/bin/init.c         /bin/init, the first program the kernel runs: checks the libc, files and processes, then runs /bin/sh
user/bin/sh.c           /bin/sh, the shell: line editor, history, runs programs as children and waits, `> file`, `>> file`
user/bin/echo.c         /bin/echo
user/bin/cat.c          /bin/cat
user/bin/crash.c        /bin/crash: writes to address 0, to show a crash only kills the program
user/bin/hog.c          /bin/hog: takes memory until mmap fails, to show running out only fails the program
user/bin/ping.c         /bin/ping: ICMP echo through a ping socket, with round-trip times
user/bin/fetch.c        /bin/fetch: download a page over HTTP to stdout
user/bin/host.c         /bin/host: look a name up in DNS
user/bin/sink.c         /bin/sink: holds a UDP port without reading it, so `make test-net` can flood it
initramfs/              files packed into the initramfs; they show up under / at boot
scripts/mkinitramfs.py  packs initramfs/ and the user programs into build/initramfs.tar (USTAR)
scripts/boot-test.sh    headless QEMU boot test used by `make test` and CI (also types keys and checks a screendump)
scripts/ktest.sh        runs the unit-test kernel in QEMU for `make test-kernel`: TAP on serial, pass/fail through isa-debug-exit
scripts/host-test.sh    runs `make test-host`: FAT volumes checked with fsck.fat and mtools, then damaged input of every kind
scripts/scratch-disk.py makes the scratch disks the KTESTs and `make test` give QEMU, and checks them afterwards
scripts/net-test.py     `make test-net`: a DHCP server and a pinging neighbour on the other end of QEMU's network card
scripts/bdf2psf.py      turns a BDF font into the PSF2 file the console uses
scripts/write-usb.sh    safely write the ISO to a USB stick
vendor/limine           Limine 11.4.1 bootloader binaries (BSD-2-Clause)
vendor/limine-protocol  limine.h boot protocol header (0BSD)
vendor/spleen           Spleen 8x16 console font, Latin-1 (BSD-2-Clause)
```

## Roadmap

- [x] **Boot**: Limine, UEFI + BIOS, framebuffer text console, serial, kprintf
- [x] **CPU setup**: GDT, TSS, IDT, crash screen with backtrace
- [x] **Physical memory**: page-frame allocator built from the memory map
- [x] **Virtual memory**: own page tables, kernel heap (`kmalloc`)
- [x] **Interrupts from hardware**: ACPI tables (MADT), Local APIC + I/O APIC, timer
- [x] **Keyboard**: PS/2, a shell
- [x] **Multitasking**: kernel threads, scheduler, context switch, locks
- [x] **User mode**: ring 3, syscalls, ELF loader, processes, a user-space shell
- [x] **Storage**: PCI enumeration, AHCI and NVMe drivers, partitions, FAT12/16/32
- [x] **USB**: xHCI + HID keyboard (most modern laptops have no PS/2)
- [x] **SMP**: every CPU core runs threads
- [x] **Networking**: Intel e1000, DHCP, TCP/IP, sockets, `ping`, `host`, `fetch`
- [ ] **Real hardware and first release**: everything above is tested in QEMU; try it on physical PCs and tag v0.1.0
- [ ] **Unix user space**: floating point, file syscalls, pipes, signals, a terminal, fork/exec
- [ ] **Persistent storage**: USB sticks, ext2, a root filesystem on disk
- [ ] **Networking II**: listening sockets, a sturdier TCP, more network cards
- [ ] **Desktop**: mouse, compositor, windows, a terminal emulator

The plan, issue by issue, is the [roadmap issue](https://github.com/rohit746/myos/issues/30);
the [milestones](https://github.com/rohit746/myos/milestones) show progress.
