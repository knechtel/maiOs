#include <stddef.h>
#include <stdint.h>
#include "acpi.h"

/* Leitura mínima das tabelas ACPI: só o necessário para enumerar as CPUs
 * pela MADT. Todas as tabelas ficam abaixo de 16 GiB, que boot.s mapeia por
 * identidade. */

#define PVH_START_INFO_MAGIC 0x336ec578u
#define ACPI_PHYSICAL_LIMIT 0x400000000ull

#define MADT_LOCAL_APIC 0u
#define MADT_LOCAL_X2APIC 9u
#define MADT_IO_APIC 1u
#define MADT_SOURCE_OVERRIDE 2u
#define OVERRIDE_LIMIT 16u

/* Primeiro IOAPIC e redirecionamentos de IRQ legados (ISA/PCI -> GSI), lidos
 * junto com as CPUs. */
static uint32_t ioapic_address, ioapic_gsi_base;
static struct { uint8_t irq; uint16_t flags; uint32_t gsi; } overrides[OVERRIDE_LIMIT];
static unsigned int override_count;

int acpi_ioapic(uint32_t *address, uint32_t *gsi_base)
{
    if (!ioapic_address) return 0;
    *address = ioapic_address;
    *gsi_base = ioapic_gsi_base;
    return 1;
}

uint32_t acpi_irq_to_gsi(uint8_t irq, uint16_t *flags)
{
    for (unsigned int i = 0; i < override_count; ++i)
        if (overrides[i].irq == irq) {
            *flags = overrides[i].flags;
            return overrides[i].gsi;
        }
    *flags = 0;
    return irq;
}
#define MADT_CPU_ENABLED 1u
#define MADT_CPU_ONLINE_CAPABLE 2u

typedef struct __attribute__((packed)) {
    char signature[8];
    uint8_t checksum;
    char oem[6];
    uint8_t revision;
    uint32_t rsdt;
    uint32_t length;
    uint64_t xsdt;
    uint8_t extended_checksum;
    uint8_t reserved[3];
} acpi_rsdp_t;

typedef struct __attribute__((packed)) {
    char signature[4];
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oem[6];
    char oem_table[8];
    uint32_t oem_revision;
    uint32_t creator;
    uint32_t creator_revision;
} acpi_header_t;

static int checksum_ok(const void *data, size_t length)
{
    const uint8_t *bytes = data;
    uint8_t sum = 0;
    for (size_t i = 0; i < length; ++i) sum = (uint8_t)(sum + bytes[i]);
    return sum == 0;
}

static int same(const char *a, const char *b, size_t length)
{
    for (size_t i = 0; i < length; ++i) if (a[i] != b[i]) return 0;
    return 1;
}

static const acpi_rsdp_t *rsdp_at(uint64_t address)
{
    if (!address || address >= ACPI_PHYSICAL_LIMIT) return 0;
    const acpi_rsdp_t *rsdp = (const acpi_rsdp_t *)(uintptr_t)address;
    if (!same(rsdp->signature, "RSD PTR ", 8) || !checksum_ok(rsdp, 20)) return 0;
    return rsdp;
}

static const acpi_rsdp_t *rsdp_scan(uint64_t start, uint64_t end)
{
    for (uint64_t address = start; address + sizeof(acpi_rsdp_t) <= end; address += 16) {
        const acpi_rsdp_t *rsdp = rsdp_at(address);
        if (rsdp) return rsdp;
    }
    return 0;
}

static const acpi_rsdp_t *rsdp_find(uint32_t boot_magic, uint32_t boot_info)
{
    (void)boot_magic;
    if (boot_info) {
        const volatile uint32_t *info = (const volatile uint32_t *)(uintptr_t)boot_info;
        if (info[0] == PVH_START_INFO_MAGIC) {
            const acpi_rsdp_t *rsdp =
                rsdp_at(*(const volatile uint64_t *)(uintptr_t)(boot_info + 32));
            if (rsdp) return rsdp;
        }
    }
    /* Segmento da EBDA na BIOS Data Area. O asm esconde o endereço constante
     * do GCC, que trataria a leitura da página zero como acesso inválido. */
    uintptr_t bda_ebda = 0x40E;
    __asm__("" : "+r"(bda_ebda));
    uint64_t ebda = (uint64_t)*(const volatile uint16_t *)bda_ebda << 4;
    if (ebda >= 0x80000u && ebda < 0xA0000u) {
        const acpi_rsdp_t *rsdp = rsdp_scan(ebda, ebda + 1024);
        if (rsdp) return rsdp;
    }
    return rsdp_scan(0xE0000u, 0x100000u);
}

static const acpi_header_t *table_at(uint64_t address, const char *signature)
{
    if (!address || address >= ACPI_PHYSICAL_LIMIT) return 0;
    const acpi_header_t *table = (const acpi_header_t *)(uintptr_t)address;
    if (signature && !same(table->signature, signature, 4)) return 0;
    if (table->length < sizeof(*table) || !checksum_ok(table, table->length)) return 0;
    return table;
}

static const acpi_header_t *find_table(const acpi_rsdp_t *rsdp, const char *signature)
{
    if (rsdp->revision >= 2 && rsdp->xsdt) {
        const acpi_header_t *xsdt = table_at(rsdp->xsdt, "XSDT");
        if (xsdt) {
            size_t count = (xsdt->length - sizeof(*xsdt)) / 8;
            const uint8_t *entries = (const uint8_t *)(xsdt + 1);
            for (size_t i = 0; i < count; ++i) {
                uint64_t address;
                __builtin_memcpy(&address, entries + i * 8, 8);
                const acpi_header_t *table = table_at(address, signature);
                if (table) return table;
            }
        }
    }
    const acpi_header_t *rsdt = table_at(rsdp->rsdt, "RSDT");
    if (!rsdt) return 0;
    size_t count = (rsdt->length - sizeof(*rsdt)) / 4;
    const uint8_t *entries = (const uint8_t *)(rsdt + 1);
    for (size_t i = 0; i < count; ++i) {
        uint32_t address;
        __builtin_memcpy(&address, entries + i * 4, 4);
        const acpi_header_t *table = table_at(address, signature);
        if (table) return table;
    }
    return 0;
}

unsigned int acpi_madt_cpus(uint32_t boot_magic, uint32_t boot_info,
                            uint32_t *apic_ids, unsigned int capacity)
{
    const acpi_rsdp_t *rsdp = rsdp_find(boot_magic, boot_info);
    if (!rsdp || !apic_ids || !capacity) return 0;
    const acpi_header_t *madt = find_table(rsdp, "APIC");
    if (!madt) return 0;

    unsigned int count = 0;
    const uint8_t *cursor = (const uint8_t *)madt + sizeof(*madt) + 8; /* LAPIC addr + flags */
    const uint8_t *end = (const uint8_t *)madt + madt->length;
    override_count = 0;
    while (cursor + 2 <= end) {
        uint8_t type = cursor[0], length = cursor[1];
        if (length < 2 || cursor + length > end) break;
        uint32_t apic_id = 0, flags = 0;
        int processor = 0;
        if (type == MADT_IO_APIC && length >= 12 && !ioapic_address) {
            __builtin_memcpy(&ioapic_address, cursor + 4, 4);
            __builtin_memcpy(&ioapic_gsi_base, cursor + 8, 4);
        } else if (type == MADT_SOURCE_OVERRIDE && length >= 10 &&
                   override_count < OVERRIDE_LIMIT) {
            overrides[override_count].irq = cursor[3];
            __builtin_memcpy(&overrides[override_count].gsi, cursor + 4, 4);
            __builtin_memcpy(&overrides[override_count].flags, cursor + 8, 2);
            ++override_count;
        } else if (type == MADT_LOCAL_APIC && length >= 8) {
            apic_id = cursor[3];
            __builtin_memcpy(&flags, cursor + 4, 4);
            processor = 1;
        } else if (type == MADT_LOCAL_X2APIC && length >= 16) {
            __builtin_memcpy(&apic_id, cursor + 4, 4);
            __builtin_memcpy(&flags, cursor + 8, 4);
            processor = 1;
        }
        if (processor && count < capacity &&
            (flags & (MADT_CPU_ENABLED | MADT_CPU_ONLINE_CAPABLE))) {
            int duplicate = 0;
            for (unsigned int i = 0; i < count; ++i) duplicate |= apic_ids[i] == apic_id;
            if (!duplicate) apic_ids[count++] = apic_id;
        }
        cursor += length;
    }
    return count;
}
