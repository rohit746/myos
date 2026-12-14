// PCI (pci.c): driver matching, and, end to end, what pci.c sets up for two
// of QEMU's devices, which scripts/ktest.sh gives it.
//
//   edu (1234:11e8), QEMU's teaching device: its BAR 0 is mapped and read
//   (an ID register, and a register that returns what is written to it,
//   inverted), then it is told to raise an interrupt, which must arrive as
//   an MSI.
//
//   igb (8086:10c9), QEMU's Intel 82576 NIC, the only QEMU device whose
//   MSI-X vectors the guest can fire directly: in MSI-X mode, writing bit n
//   of its Extended Interrupt Cause Set register raises vector n. It sits
//   behind a PCIe root port, so the scan has to go through a bridge. A real
//   82576 is left alone: only QEMU's carries Red Hat's subsystem ID.
//
// The drivers below only claim the devices (during pci_init(), at boot);
// the KTESTs do the rest.

#include <errno.h>
#include <ktest.h>
#include <pci.h>
#include <time.h>

#define WAIT_MS 200

#define QEMU_SUBSYS_VENDOR 0x1af4 // Red Hat, Inc.
#define QEMU_SUBSYS_ID     0x1100

// Driver match entries against made-up devices: by ID, by full class code,
// by class and subclass.
KTEST(pci_driver_matching) {
    struct pci_dev xhci = {.vendor = 0x8086, .device = 0xa36d, .class_code = 0x0c, .subclass = 0x03, .prog_if = 0x30};
    struct pci_dev ehci = {.vendor = 0x8086, .device = 0xa36d, .class_code = 0x0c, .subclass = 0x03, .prog_if = 0x20};
    const struct pci_id by_id = {0x8086, 0xa36d, 0, 0};
    const struct pci_id other_id = {0x8086, 0xa36e, 0, 0};
    const struct pci_id xhci_class = {PCI_ANY_ID, PCI_ANY_ID, PCI_CLASS(0x0c, 0x03, 0x30), PCI_CLASS_MASK_ALL};
    const struct pci_id usb_class = {PCI_ANY_ID, PCI_ANY_ID, PCI_CLASS(0x0c, 0x03, 0), PCI_CLASS_MASK_SUBCLASS};
    KEXPECT(pci_id_matches(&by_id, &xhci));
    KEXPECT(!pci_id_matches(&other_id, &xhci));
    KEXPECT(pci_id_matches(&xhci_class, &xhci));
    KEXPECT(!pci_id_matches(&xhci_class, &ehci));
    KEXPECT(pci_id_matches(&usb_class, &xhci));
    KEXPECT(pci_id_matches(&usb_class, &ehci));
}

// Wait (with interrupts on) for `*count` to become non-zero.
static bool wait_for(volatile uint64_t *count) {
    uint64_t deadline = clock_monotonic_ns() + WAIT_MS * NS_PER_MS;
    while (*count == 0 && clock_monotonic_ns() < deadline) __asm__ volatile("pause");
    return *count != 0;
}

// ---------------------------------------------------------------------------
// edu: MMIO and MSI
// ---------------------------------------------------------------------------

#define EDU_ID         0x00 // 0xRRrr00ed: major.minor version, then 0xed
#define EDU_LIVENESS   0x04 // reads back the bitwise NOT of what was written
#define EDU_IRQ_STATUS 0x24
#define EDU_IRQ_RAISE  0x60 // OR the value into the status and raise the interrupt
#define EDU_IRQ_ACK    0x64 // clear these status bits

static struct pci_dev *edu;
static volatile uint32_t *edu_regs;
static volatile uint64_t msi_count;

static void edu_interrupt(struct interrupt_frame *f) {
    uint32_t status = edu_regs[EDU_IRQ_STATUS / 4];
    edu_regs[EDU_IRQ_ACK / 4] = status;
    msi_count++;
}

static bool edu_probe(struct pci_dev *d) {
    edu = d;
    return true;
}

static const struct pci_id edu_ids[] = {
    {0x1234, 0x11e8, 0, 0},
    {0},
};
PCI_DRIVER(edu, edu_ids, edu_probe);

KTEST(pci_edu_bar_and_msi) {
    KASSERT(edu != NULL); // scripts/ktest.sh gives QEMU one
    edu_regs = pci_map_bar(edu, 0);
    KASSERT(edu_regs != NULL);
    pci_enable(edu);
    KEXPECT_EQ(edu_regs[EDU_ID / 4] & 0xff, 0xed);
    edu_regs[EDU_LIVENESS / 4] = 0x12345678;
    KEXPECT_EQ(edu_regs[EDU_LIVENESS / 4], ~0x12345678u);
    int vector = pci_enable_msi(edu, edu_interrupt);
    if (vector < 0) {
        KFAIL("no MSI: %s", strerror(-vector));
        return;
    }
    edu_regs[EDU_IRQ_RAISE / 4] = 1;
    if (!wait_for(&msi_count)) KFAIL("no MSI on vector 0x%x", vector);
}

// ---------------------------------------------------------------------------
// igb: MSI-X
// ---------------------------------------------------------------------------

#define IGB_GPIE 0x1514 // General Purpose Interrupt Enable
#define IGB_EICS 0x1520 // Extended Interrupt Cause Set
#define IGB_EIMS 0x1524 // Extended Interrupt Mask Set
#define IGB_EIMC 0x1528 // Extended Interrupt Mask Clear
#define IGB_EICR 0x1580 // Extended Interrupt Cause Read (reading clears it)

#define GPIE_MSIX_MODE (1u << 4)

static struct pci_dev *igb;
static volatile uint32_t *igb_regs;
static volatile uint64_t msix_count;

static void igb_interrupt(struct interrupt_frame *f) {
    (void)igb_regs[IGB_EICR / 4];
    msix_count++;
}

static bool igb_probe(struct pci_dev *d) {
    if (d->subsys_vendor != QEMU_SUBSYS_VENDOR || d->subsys_id != QEMU_SUBSYS_ID) return false;
    igb = d;
    return true;
}

static const struct pci_id igb_ids[] = {
    {0x8086, 0x10c9, 0, 0},
    {0},
};
PCI_DRIVER(igb_test, igb_ids, igb_probe);

KTEST(pci_igb_msix_behind_a_bridge) {
    KASSERT(igb != NULL); // scripts/ktest.sh gives QEMU one, behind a root port
    KEXPECT(igb->bus != 0);
    igb_regs = pci_map_bar(igb, 0);
    KASSERT(igb_regs != NULL);
    pci_enable(igb);
    int vector = pci_enable_msix(igb, 0, igb_interrupt);
    if (vector < 0) {
        KFAIL("no MSI-X: %s", strerror(-vector));
        return;
    }
    igb_regs[IGB_GPIE / 4] = GPIE_MSIX_MODE;
    igb_regs[IGB_EIMS / 4] = 1; // vector 0
    igb_regs[IGB_EICS / 4] = 1;
    bool ok = wait_for(&msix_count);
    igb_regs[IGB_EIMC / 4] = ~0u; // nothing else from it
    if (!ok) KFAIL("no MSI-X on vector 0x%x", vector);
}
