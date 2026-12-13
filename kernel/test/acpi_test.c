// The MADT summary's arithmetic.

#include <acpi.h>
#include <ktest.h>

// Like the Getac laptop in docs/HARDWARE.md: 16 CPUs, and a LINT1 NMI entry
// for each of 24 processor UIDs.
KTEST(lint_nmi_counts_cpus_not_entries) {
    struct acpi_cpu cpus[17];
    struct acpi_lapic_nmi nmis[24];
    for (uint32_t i = 0; i < 17; i++) cpus[i] = (struct acpi_cpu){.apic_id = i, .uid = i, .enabled = i < 16};
    for (uint32_t i = 0; i < 24; i++) nmis[i] = (struct acpi_lapic_nmi){.uid = i, .lint = 1};
    KEXPECT_EQ(acpi_lint_nmi_cpus(cpus, 17, nmis, 24, 1), 16); // the disabled CPU 16 doesn't count
    KEXPECT_EQ(acpi_lint_nmi_cpus(cpus, 17, nmis, 24, 0), 0);
    KEXPECT_EQ(acpi_lint_nmi_cpus(cpus, 17, nmis, 8, 1), 8); // only some CPUs wired
}

KTEST(lint_nmi_all_cpus_entry) {
    struct acpi_cpu cpus[4];
    for (uint32_t i = 0; i < 4; i++) cpus[i] = (struct acpi_cpu){.apic_id = i, .uid = i, .enabled = true};
    struct acpi_lapic_nmi all = {.uid = ACPI_ALL_CPUS, .lint = 1};
    KEXPECT_EQ(acpi_lint_nmi_cpus(cpus, 4, &all, 1, 1), 4);
    struct acpi_lapic_nmi twice[2] = {{.uid = 2, .lint = 1}, {.uid = 2, .lint = 1}};
    KEXPECT_EQ(acpi_lint_nmi_cpus(cpus, 4, twice, 2, 1), 1); // a CPU listed twice counts once
}
