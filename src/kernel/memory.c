#include <stddef.h>
#include <stdint.h>
#include "memory.h"
#include "scheduler.h"

#define PAGE_SIZE 4096ull
#define PAGE_PRESENT 0x001ull
#define PAGE_WRITABLE 0x002ull
#define PAGE_USER 0x004ull
#define PAGE_SHARED 0x200ull
#define PAGE_RESERVED 0x400ull
#define PAGE_PREPARING 0x800ull
#define PAGE_COW (1ull << 52)
#define PAGE_COW_WRITABLE (1ull << 53)
/* Reserved pages that may be touched: a zero page is allocated on first access
 * (page fault, or a kernel copy to/from user memory). */
#define PAGE_LAZY (1ull << 54)
#define PAGE_LAZY_WRITABLE (1ull << 55)
#define PAGE_ADDRESS 0x000ffffffffff000ull
#define FREE_PAGE_CAPACITY (MAIOS_PHYSICAL_LIMIT / PAGE_SIZE)

/* Pages are handed out in address order through the RAM ranges, skipping the
 * holes between them (e.g. the PCI hole below 4 GiB); next_free_page is the
 * next fresh page and current_range the range that holds it. */
static memory_range_t ranges[MAIOS_MEMORY_RANGE_LIMIT];
static unsigned int range_count, current_range;
static uint64_t next_free_page;
static uint64_t physical_memory_limit; /* end of the highest range */
static uint32_t free_pages[FREE_PAGE_CAPACITY]; /* page numbers (address / PAGE_SIZE) */
static uint32_t free_page_count;
static uint16_t shared_page_mappings[FREE_PAGE_CAPACITY];
static uint16_t cow_page_mappings[FREE_PAGE_CAPACITY];
static uint64_t first_free_page;
extern uint64_t pml4_table[];
extern uint64_t pdpt_table[];
extern uint8_t _kernel_end[];
static uint64_t *active_pml4;

static uint64_t align_page(uint64_t address)
{
    return (address + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
}

/* Index of the range that holds address, or the first range after it
 * (range_count when there is none). An address at a range's end belongs to it:
 * that is where a range's last allocation leaves next_free_page. */
static unsigned int range_at(uint64_t address)
{
    unsigned int i = 0;
    while (i < range_count && address > ranges[i].end) ++i;
    return i;
}

static int page_in_ram(uint64_t address)
{
    unsigned int i = range_at(address);
    return i < range_count && address >= ranges[i].base && address < ranges[i].end;
}

int memory_init(const memory_range_t *input, unsigned int count)
{
    uint64_t kernel_end = align_page((uint64_t)(uintptr_t)_kernel_end);
    range_count = 0;
    for (unsigned int i = 0; i < count; ++i) {
        uint64_t base = align_page(input[i].base);
        uint64_t end = input[i].end & ~(PAGE_SIZE - 1);
        if (base < kernel_end) base = kernel_end;
        if (end > MAIOS_PHYSICAL_LIMIT) end = MAIOS_PHYSICAL_LIMIT;
        if (base >= end) continue;
        /* Insert sorted by base; overlapping entries are merged. */
        unsigned int at = 0;
        while (at < range_count && ranges[at].base < base) ++at;
        if (at > 0 && ranges[at - 1].end >= base) {
            if (ranges[at - 1].end < end) ranges[at - 1].end = end;
            continue;
        }
        if (at < range_count && ranges[at].base <= end) {
            ranges[at].base = base;
            if (ranges[at].end < end) ranges[at].end = end;
            continue;
        }
        if (range_count == MAIOS_MEMORY_RANGE_LIMIT) continue;
        for (unsigned int j = range_count; j > at; --j) ranges[j] = ranges[j - 1];
        ranges[at] = (memory_range_t){base, end};
        ++range_count;
    }
    if (!range_count) return 0;
    current_range = 0;
    next_free_page = ranges[0].base;
    physical_memory_limit = ranges[range_count - 1].end;
    first_free_page = next_free_page;
    free_page_count = 0;
    pml4_table[0] |= PAGE_USER;
    for (unsigned int i = 1; i < 256; ++i) {
        pml4_table[i] = 0;
    }
    for (unsigned int i = 256; i < 512; ++i) pdpt_table[i] = 0;
    active_pml4 = pml4_table;
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
    return 1;
}

uint64_t memory_usable_bytes(void)
{
    uint64_t total = 0;
    for (unsigned int i = 0; i < range_count; ++i) total += ranges[i].end - ranges[i].base;
    return total;
}

uint64_t memory_alloc_page(void)
{
    uint64_t page;
    if (free_page_count) page = (uint64_t)free_pages[--free_page_count] * PAGE_SIZE;
    else {
        if (!next_free_page) return 0;
        while (current_range < range_count &&
               next_free_page + PAGE_SIZE > ranges[current_range].end) {
            if (++current_range < range_count) next_free_page = ranges[current_range].base;
        }
        if (current_range >= range_count) return 0;
        page = next_free_page;
        next_free_page += PAGE_SIZE;
    }
    uint8_t *bytes = (uint8_t *)(uintptr_t)page;
    for (size_t i = 0; i < PAGE_SIZE; ++i) bytes[i] = 0;
    return page;
}

void memory_free_page(uint64_t physical_address)
{
    if (physical_address < first_free_page || physical_address >= next_free_page ||
        (physical_address & (PAGE_SIZE - 1)) || free_page_count >= FREE_PAGE_CAPACITY ||
        !page_in_ram(physical_address))
        return;
    free_pages[free_page_count++] = (uint32_t)(physical_address / PAGE_SIZE);
}

uint64_t memory_checkpoint(void)
{
    return next_free_page;
}

void memory_reset_user(uint64_t checkpoint)
{
    if (!checkpoint || checkpoint > next_free_page) return;
    for (unsigned int i = 1; i < 256; ++i) active_pml4[i] = 0;
    free_page_count = 0;
    uint64_t *active_pdpt = (uint64_t *)(uintptr_t)(active_pml4[0] & PAGE_ADDRESS);
    for (unsigned int i = 256; i < 512; ++i) active_pdpt[i] = 0;
    next_free_page = checkpoint;
    current_range = range_at(checkpoint);
    for (size_t i = 0; i < FREE_PAGE_CAPACITY; ++i) cow_page_mappings[i] = 0;
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
}

uint64_t memory_current_address_space(void)
{
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    return cr3 & PAGE_ADDRESS;
}

uint64_t memory_kernel_address_space(void)
{
    return (uint64_t)(uintptr_t)pml4_table;
}

void memory_switch_address_space(uint64_t address_space)
{
    if (!address_space || (address_space & (PAGE_SIZE - 1))) return;
    active_pml4 = (uint64_t *)(uintptr_t)address_space;
    __asm__ volatile("mov %0, %%cr3" : : "r"(address_space) : "memory");
}

static void copy_physical_page(uint64_t destination, uint64_t source)
{
    uint64_t *to = (uint64_t *)(uintptr_t)destination;
    const uint64_t *from = (const uint64_t *)(uintptr_t)source;
    for (size_t i = 0; i < PAGE_SIZE / sizeof(uint64_t); ++i) to[i] = from[i];
}

static void release_user_mapping(uint64_t entry)
{
    uint64_t physical = entry & PAGE_ADDRESS;
    if (!(entry & PAGE_USER) || !physical) return;
    if (entry & PAGE_SHARED) {
        uint16_t *references = &shared_page_mappings[physical / PAGE_SIZE];
        if (*references) --*references;
    } else if (entry & PAGE_COW) {
        uint16_t *references = &cow_page_mappings[physical / PAGE_SIZE];
        if (--*references == 0) memory_free_page(physical);
    } else {
        memory_free_page(physical);
    }
}

void memory_clear_user_space(uint64_t address_space)
{
    if (!address_space) return;
    uint64_t *root = (uint64_t *)(uintptr_t)address_space;
    for (unsigned int i = 0; i < 256; ++i) {
        if (!(root[i] & PAGE_PRESENT)) continue;
        uint64_t pdpt_page = root[i] & PAGE_ADDRESS;
        uint64_t *pdpt = (uint64_t *)(uintptr_t)pdpt_page;
        unsigned int first = i == 0 ? 256u : 0u;
        for (unsigned int j = first; j < 512; ++j) {
            if (!(pdpt[j] & PAGE_PRESENT) || (pdpt[j] & 0x80u)) continue;
            uint64_t pd_page = pdpt[j] & PAGE_ADDRESS;
            uint64_t *pd = (uint64_t *)(uintptr_t)pd_page;
            for (unsigned int k = 0; k < 512; ++k) {
                if (!(pd[k] & PAGE_PRESENT) || (pd[k] & 0x80u)) continue;
                uint64_t pt_page = pd[k] & PAGE_ADDRESS;
                uint64_t *pt = (uint64_t *)(uintptr_t)pt_page;
                for (unsigned int m = 0; m < 512; ++m)
                    release_user_mapping(pt[m]);
                memory_free_page(pt_page);
            }
            memory_free_page(pd_page);
            pdpt[j] = 0;
        }
        if (i != 0) {
            memory_free_page(pdpt_page);
            root[i] = 0;
        }
    }
    if (address_space == memory_current_address_space()) {
        __asm__ volatile("mov %0, %%cr3" : : "r"(address_space) : "memory");
    }
}

void memory_destroy_address_space(uint64_t address_space)
{
    if (!address_space || address_space == memory_current_address_space() ||
        address_space == memory_kernel_address_space()) return;
    memory_clear_user_space(address_space);
    uint64_t *root = (uint64_t *)(uintptr_t)address_space;
    if (root[0] & PAGE_PRESENT) memory_free_page(root[0] & PAGE_ADDRESS);
    memory_free_page(address_space);
}

int memory_create_address_space(uint64_t *address_space)
{
    if (!address_space) return 0;
    *address_space = 0;
    uint64_t root_page = memory_alloc_page();
    if (!root_page) return 0;
    uint64_t pdpt_page = memory_alloc_page();
    if (!pdpt_page) {
        memory_free_page(root_page);
        return 0;
    }
    uint64_t *root = (uint64_t *)(uintptr_t)root_page;
    uint64_t *pdpt = (uint64_t *)(uintptr_t)pdpt_page;
    root[0] = pdpt_page | (pml4_table[0] & ~PAGE_ADDRESS);
    for (unsigned int i = 0; i < 256; ++i) pdpt[i] = pdpt_table[i];
    for (unsigned int i = 256; i < 512; ++i) root[i] = pml4_table[i];
    *address_space = root_page;
    return 1;
}

int memory_clone_address_space(uint64_t *address_space)
{
    if (!address_space) return 0;
    *address_space = 0;
    uint64_t source_root = memory_current_address_space();
    uint64_t root_page = memory_alloc_page();
    if (!root_page) return 0;
    copy_physical_page(root_page, source_root);
    uint64_t *source = (uint64_t *)(uintptr_t)source_root;
    uint64_t *target = (uint64_t *)(uintptr_t)root_page;
    target[0] = 0;
    for (unsigned int i = 1; i < 256; ++i) target[i] = 0;

    for (unsigned int i = 0; i < 256; ++i) {
        if (!(source[i] & PAGE_PRESENT)) continue;
        uint64_t source_pdpt_page = source[i] & PAGE_ADDRESS;
        uint64_t target_pdpt_page = memory_alloc_page();
        if (!target_pdpt_page) goto fail;
        target[i] = target_pdpt_page | (source[i] & ~PAGE_ADDRESS);
        copy_physical_page(target_pdpt_page, source_pdpt_page);
        uint64_t *source_pdpt = (uint64_t *)(uintptr_t)source_pdpt_page;
        uint64_t *target_pdpt = (uint64_t *)(uintptr_t)target_pdpt_page;
        unsigned int first = i == 0 ? 256u : 0u;
        for (unsigned int j = first; j < 512; ++j) target_pdpt[j] = 0;
        for (unsigned int j = first; j < 512; ++j) {
            if (!(source_pdpt[j] & PAGE_PRESENT) || (source_pdpt[j] & 0x80u)) continue;
            uint64_t source_pd_page = source_pdpt[j] & PAGE_ADDRESS;
            uint64_t target_pd_page = memory_alloc_page();
            if (!target_pd_page) goto fail;
            target_pdpt[j] = target_pd_page | (source_pdpt[j] & ~PAGE_ADDRESS);
            copy_physical_page(target_pd_page, source_pd_page);
            uint64_t *source_pd = (uint64_t *)(uintptr_t)source_pd_page;
            uint64_t *target_pd = (uint64_t *)(uintptr_t)target_pd_page;
            for (unsigned int k = 0; k < 512; ++k) target_pd[k] = 0;
            for (unsigned int k = 0; k < 512; ++k) {
                if (!(source_pd[k] & PAGE_PRESENT) || (source_pd[k] & 0x80u)) continue;
                uint64_t source_pt_page = source_pd[k] & PAGE_ADDRESS;
                uint64_t target_pt_page = memory_alloc_page();
                if (!target_pt_page) goto fail;
                target_pd[k] = target_pt_page | (source_pd[k] & ~PAGE_ADDRESS);
                uint64_t *source_pt = (uint64_t *)(uintptr_t)source_pt_page;
                uint64_t *target_pt = (uint64_t *)(uintptr_t)target_pt_page;
                for (unsigned int m = 0; m < 512; ++m) {
                    uint64_t entry = source_pt[m];
                    if (!(entry & PAGE_USER) || !(entry & PAGE_ADDRESS)) {
                        target_pt[m] = entry;
                        continue;
                    }
                    if (entry & PAGE_SHARED) {
                        uint16_t *mappings = &shared_page_mappings[(entry & PAGE_ADDRESS) / PAGE_SIZE];
                        if (*mappings == UINT16_MAX) goto fail;
                        ++*mappings;
                        target_pt[m] = entry;
                        continue;
                    }
                    uint16_t *mappings = &cow_page_mappings[(entry & PAGE_ADDRESS) / PAGE_SIZE];
                    if (entry & PAGE_COW) {
                        if (*mappings == UINT16_MAX) goto fail;
                        ++*mappings;
                    } else {
                        *mappings = 2;
                        if (entry & PAGE_WRITABLE) entry |= PAGE_COW_WRITABLE;
                        entry = (entry & ~PAGE_WRITABLE) | PAGE_COW;
                        source_pt[m] = entry;
                    }
                    target_pt[m] = entry;
                }
            }
        }
    }
    __asm__ volatile("mov %0, %%cr3" : : "r"(source_root) : "memory");
    *address_space = root_page;
    return 1;

fail:
    __asm__ volatile("mov %0, %%cr3" : : "r"(source_root) : "memory");
    memory_destroy_address_space(root_page);
    return 0;
}

static uint64_t *user_pte(uint64_t virtual_address, int create)
{
    if (virtual_address < MAIOS_USER_BASE || virtual_address >= MAIOS_USER_LIMIT)
        return 0;
    unsigned int pml4_index = (unsigned int)((virtual_address >> 39) & 0x1ffu);
    unsigned int pdpt_index = (unsigned int)((virtual_address >> 30) & 0x1ffu);
    unsigned int pd_index = (unsigned int)((virtual_address >> 21) & 0x1ffu);
    unsigned int pt_index = (unsigned int)((virtual_address >> 12) & 0x1ffu);
    if (pml4_index >= 256) return 0;

    if (!active_pml4) active_pml4 = pml4_table;
    uint64_t pml4_entry = active_pml4[pml4_index];
    if (!(pml4_entry & PAGE_PRESENT)) {
        if (!create) return 0;
        uint64_t page = memory_alloc_page();
        if (!page) return 0;
        active_pml4[pml4_index] = page | PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER;
        pml4_entry = active_pml4[pml4_index];
    }
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4_entry & PAGE_ADDRESS);

    uint64_t pdpt_entry = pdpt[pdpt_index];
    if (!(pdpt_entry & PAGE_PRESENT)) {
        if (!create) return 0;
        uint64_t page = memory_alloc_page();
        if (!page) return 0;
        pdpt[pdpt_index] = page | PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER;
        pdpt_entry = pdpt[pdpt_index];
    }
    uint64_t *pd = (uint64_t *)(uintptr_t)(pdpt_entry & PAGE_ADDRESS);
    uint64_t pd_entry = pd[pd_index];
    if (!(pd_entry & PAGE_PRESENT)) {
        if (!create) return 0;
        uint64_t page = memory_alloc_page();
        if (!page) return 0;
        pd[pd_index] = page | PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER;
        pd_entry = pd[pd_index];
    }
    uint64_t *pt = (uint64_t *)(uintptr_t)(pd_entry & PAGE_ADDRESS);
    return &pt[pt_index];
}

/* Gives a lazily reserved page its zero-filled physical page. */
static int materialize_lazy(uint64_t *entry, uint64_t virtual_address, int write)
{
    uint64_t mapping = *entry;
    if ((mapping & PAGE_PRESENT) || !(mapping & PAGE_USER) || !(mapping & PAGE_RESERVED) ||
        !(mapping & PAGE_LAZY) || (mapping & PAGE_ADDRESS)) return 0;
    if (write && !(mapping & PAGE_LAZY_WRITABLE)) return 0;
    uint64_t physical = memory_alloc_page();
    if (!physical) return 0;
    *entry = physical | PAGE_PRESENT | PAGE_USER | PAGE_RESERVED |
             ((mapping & PAGE_LAZY_WRITABLE) ? PAGE_WRITABLE : 0);
    __asm__ volatile("invlpg (%0)" : : "r"((uintptr_t)virtual_address) : "memory");
    return 1;
}

static int make_private(uint64_t *entry, uint64_t virtual_address)
{
    if (!(*entry & PAGE_COW)) return 1;
    scheduler_critical_enter();
    uint64_t mapping = *entry;
    if (!(mapping & PAGE_COW)) {
        scheduler_critical_leave();
        return 1;
    }
    uint64_t physical = mapping & PAGE_ADDRESS;
    uint16_t *references = &cow_page_mappings[physical / PAGE_SIZE];
    if (*references > 1) {
        uint64_t copy = memory_alloc_page();
        if (!copy) {
            scheduler_critical_leave();
            return 0;
        }
        copy_physical_page(copy, physical);
        physical = copy;
    }
    --*references;
    uint64_t flags = mapping & ~(PAGE_ADDRESS | PAGE_COW | PAGE_COW_WRITABLE);
    if (mapping & PAGE_COW_WRITABLE) flags |= PAGE_WRITABLE;
    *entry = physical | flags;
    __asm__ volatile("invlpg (%0)" : : "r"((uintptr_t)virtual_address) : "memory");
    scheduler_critical_leave();
    return 1;
}

int memory_handle_user_write_fault(uint64_t address, uint64_t error)
{
    uint64_t page = address & ~(PAGE_SIZE - 1);
    uint64_t *entry = user_pte(page, 0);
    if (!entry) return 0;
    if (!(error & 1u)) return materialize_lazy(entry, page, (error & 2u) != 0);
    const uint64_t required = PAGE_PRESENT | PAGE_USER | PAGE_COW | PAGE_COW_WRITABLE;
    return (*entry & required) == required && make_private(entry, page);
}

int memory_map_user_page(uint64_t virtual_address, uint64_t physical_address,
                         int writable)
{
    if ((virtual_address & (PAGE_SIZE - 1)) ||
        (physical_address & (PAGE_SIZE - 1)) ||
        physical_address >= physical_memory_limit) return 0;
    uint64_t *entry = user_pte(virtual_address, 1);
    if (!entry) return 0;
    if (*entry & PAGE_PRESENT) {
        if (writable) {
            if (!make_private(entry, virtual_address)) return 0;
            *entry |= PAGE_WRITABLE;
            __asm__ volatile("invlpg (%0)" : : "r"((uintptr_t)virtual_address) : "memory");
        }
        return 1;
    }
    *entry = physical_address | PAGE_PRESENT | PAGE_USER |
             (writable ? PAGE_WRITABLE : 0);
    __asm__ volatile("invlpg (%0)" : : "r"((uintptr_t)virtual_address) : "memory");
    return 1;
}

int memory_map_user_page_shared(uint64_t virtual_address, uint64_t physical_address,
                                int writable)
{
    if (physical_address >= physical_memory_limit || (physical_address & (PAGE_SIZE - 1)))
        return 0;
    uint16_t *mappings = &shared_page_mappings[physical_address / PAGE_SIZE];
    if (*mappings == UINT16_MAX) return 0;
    uint64_t *previous = user_pte(virtual_address, 0);
    if (previous && (*previous & (PAGE_PRESENT | PAGE_RESERVED))) return 0;
    if (!memory_map_user_page(virtual_address, physical_address, writable)) return 0;
    uint64_t *entry = user_pte(virtual_address, 0);
    if (!entry) return 0;
    ++*mappings;
    *entry |= PAGE_SHARED;
    __asm__ volatile("invlpg (%0)" : : "r"((uintptr_t)virtual_address) : "memory");
    return 1;
}

int memory_page_ref(uint64_t physical_address)
{
    if (physical_address >= physical_memory_limit || (physical_address & (PAGE_SIZE - 1)))
        return 0;
    uint16_t *references = &cow_page_mappings[physical_address / PAGE_SIZE];
    if (*references == UINT16_MAX) return 0;
    ++*references;
    return 1;
}

void memory_page_unref(uint64_t physical_address)
{
    if (physical_address >= physical_memory_limit || (physical_address & (PAGE_SIZE - 1)))
        return;
    uint16_t *references = &cow_page_mappings[physical_address / PAGE_SIZE];
    if (*references && --*references == 0) memory_free_page(physical_address);
}

int memory_map_user_page_cow(uint64_t virtual_address, uint64_t physical_address,
                             int writable)
{
    if ((virtual_address & (PAGE_SIZE - 1)) || (physical_address & (PAGE_SIZE - 1)) ||
        physical_address >= physical_memory_limit) return 0;
    uint64_t *entry = user_pte(virtual_address, 1);
    if (!entry || (*entry & (PAGE_PRESENT | PAGE_RESERVED))) return 0;
    if (!memory_page_ref(physical_address)) return 0;
    *entry = physical_address | PAGE_PRESENT | PAGE_USER | PAGE_COW |
             (writable ? PAGE_COW_WRITABLE : 0);
    __asm__ volatile("invlpg (%0)" : : "r"((uintptr_t)virtual_address) : "memory");
    return 1;
}

unsigned int memory_shared_page_mappings(uint64_t physical_address)
{
    return shared_page_mappings[physical_address / PAGE_SIZE];
}

void memory_reset_shared_page_mappings(uint64_t physical_address)
{
    shared_page_mappings[physical_address / PAGE_SIZE] = 0;
}

int memory_user_page_mapped(uint64_t virtual_address)
{
    uint64_t *entry = user_pte(virtual_address, 0);
    return entry && (*entry & PAGE_USER) && (*entry & (PAGE_PRESENT | PAGE_RESERVED));
}

uint64_t memory_user_shared_page(uint64_t virtual_address, int *writable)
{
    uint64_t *entry = user_pte(virtual_address, 0);
    const uint64_t required = PAGE_PRESENT | PAGE_USER | PAGE_SHARED;
    if (!entry || (*entry & required) != required) return 0;
    if (writable) *writable = (*entry & PAGE_WRITABLE) != 0;
    return *entry & PAGE_ADDRESS;
}

int memory_load_to_user(uint64_t destination, const void *source, size_t length)
{
    const uint8_t *input = source;
    if (destination < MAIOS_USER_BASE || destination > MAIOS_USER_LIMIT ||
        length > MAIOS_USER_LIMIT - destination) return 0;
    while (length) {
        uint64_t virtual_page = destination & ~(PAGE_SIZE - 1);
        uint64_t *entry = user_pte(virtual_page, 0);
        if (entry && !(*entry & PAGE_PRESENT)) (void)materialize_lazy(entry, virtual_page, 1);
        if (!entry || !(*entry & PAGE_PRESENT) || !(*entry & PAGE_USER) ||
            !make_private(entry, virtual_page)) return 0;
        size_t offset = (size_t)(destination & (PAGE_SIZE - 1));
        size_t count = PAGE_SIZE - offset;
        if (count > length) count = length;
        uint8_t *physical = (uint8_t *)(uintptr_t)((*entry & PAGE_ADDRESS) + offset);
        for (size_t i = 0; i < count; ++i) physical[i] = input[i];
        destination += count;
        input += count;
        length -= count;
    }
    return 1;
}

static int user_range_valid(uint64_t address, size_t length)
{
    return address >= MAIOS_USER_BASE && address < MAIOS_USER_LIMIT && length &&
           !(address & (PAGE_SIZE - 1)) && length <= MAIOS_USER_LIMIT - address &&
           !(length & (PAGE_SIZE - 1));
}

int memory_reserve_user(uint64_t address, size_t length)
{
    if (!user_range_valid(address, length)) return 0;
    uint64_t end = address + length;
    for (uint64_t current = address; current < end; current += PAGE_SIZE) {
        uint64_t *entry = user_pte(current, 1);
        if (!entry || *entry) {
            if (current > address) memory_unmap_user(address, current - address);
            return 0;
        }
        *entry = PAGE_USER | PAGE_RESERVED;
        __asm__ volatile("invlpg (%0)" : : "r"((uintptr_t)current) : "memory");
    }
    return 1;
}

int memory_unmap_user(uint64_t address, size_t length)
{
    if (!user_range_valid(address, length)) return 0;
    for (uint64_t current = address; current < address + length; current += PAGE_SIZE) {
        uint64_t *entry = user_pte(current, 0);
        if (entry) {
            release_user_mapping(*entry);
            *entry = 0;
        }
        __asm__ volatile("invlpg (%0)" : : "r"((uintptr_t)current) : "memory");
    }
    return 1;
}

int memory_protect_user(uint64_t address, size_t length, int protection)
{
    if (!user_range_valid(address, length)) return 0;
    uint64_t end = address + length;
    for (uint64_t current = address; current < end; current += PAGE_SIZE)
        if (!memory_user_page_mapped(current)) return 0;

    for (uint64_t current = address; current < end; current += PAGE_SIZE) {
        uint64_t *entry = user_pte(current, 0);
        if ((*entry & PAGE_RESERVED) && !(*entry & PAGE_ADDRESS)) {
            /* Never touched: just record what a first access may do. */
            *entry &= ~(PAGE_LAZY | PAGE_LAZY_WRITABLE | PAGE_PRESENT);
            if (protection) *entry |= PAGE_LAZY | ((protection & 2) ? PAGE_LAZY_WRITABLE : 0);
            __asm__ volatile("invlpg (%0)" : : "r"((uintptr_t)current) : "memory");
            continue;
        }
        if (*entry & PAGE_RESERVED) {
            if (protection) *entry |= PAGE_PRESENT;
            else *entry &= ~PAGE_PRESENT;
            *entry &= ~PAGE_PREPARING;
        }
        uint64_t writable_flag = (*entry & PAGE_COW) ? PAGE_COW_WRITABLE : PAGE_WRITABLE;
        if (protection & 2) *entry |= writable_flag;
        else *entry &= ~writable_flag;
        __asm__ volatile("invlpg (%0)" : : "r"((uintptr_t)current) : "memory");
    }
    return 1;
}

static int user_copy(void *kernel_buffer, uint64_t user_address, size_t length,
                     int to_user)
{
    uint8_t *kernel = kernel_buffer;
    if (user_address < MAIOS_USER_BASE || user_address > MAIOS_USER_LIMIT ||
        length > MAIOS_USER_LIMIT - user_address) return 0;
    while (length) {
        uint64_t virtual_page = user_address & ~(PAGE_SIZE - 1);
        uint64_t *entry = user_pte(virtual_page, 0);
        if (entry && !(*entry & PAGE_PRESENT)) (void)materialize_lazy(entry, virtual_page, to_user);
        if (!entry || !(*entry & PAGE_PRESENT) || !(*entry & PAGE_USER)) return 0;
        if (to_user && !(*entry & PAGE_WRITABLE) &&
            (!(*entry & PAGE_COW_WRITABLE) || !make_private(entry, virtual_page))) return 0;
        uint64_t physical = (*entry & PAGE_ADDRESS) + (user_address & (PAGE_SIZE - 1));
        size_t count = PAGE_SIZE - (size_t)(user_address & (PAGE_SIZE - 1));
        if (count > length) count = length;
        uint8_t *mapped = (uint8_t *)(uintptr_t)physical;
        for (size_t i = 0; i < count; ++i) {
            if (to_user) mapped[i] = kernel[i];
            else kernel[i] = mapped[i];
        }
        kernel += count;
        user_address += count;
        length -= count;
    }
    return 1;
}

int memory_copy_from_user(void *destination, uint64_t source, size_t length)
{
    return user_copy(destination, source, length, 0);
}

int memory_copy_to_user(uint64_t destination, const void *source, size_t length)
{
    return user_copy((void *)source, destination, length, 1);
}
