#ifndef MAIOS_MEMORY_H
#define MAIOS_MEMORY_H

#include <stddef.h>
#include <stdint.h>

#define MAIOS_USER_BASE 0x0000004000000000ull
#define MAIOS_USER_LIMIT 0x0000800000000000ull

int memory_init(uint64_t physical_memory_limit);
uint64_t memory_alloc_page(void);
void memory_free_page(uint64_t physical_address);
uint64_t memory_checkpoint(void);
void memory_reset_user(uint64_t checkpoint);
int memory_map_user_page(uint64_t virtual_address, uint64_t physical_address,
                         int writable);
int memory_map_user_page_shared(uint64_t virtual_address, uint64_t physical_address,
                                int writable);
/* Copy-on-write sharing of a physical page (e.g. the file page cache).
 * memory_page_ref/unref adjust the same counter that COW mappings use; the
 * page is freed when the last reference goes away. A COW mapping never writes
 * to the shared page: the first write fault gives the process its own copy. */
int memory_page_ref(uint64_t physical_address);
void memory_page_unref(uint64_t physical_address);
int memory_map_user_page_cow(uint64_t virtual_address, uint64_t physical_address,
                             int writable);
int memory_user_page_mapped(uint64_t virtual_address);
uint64_t memory_user_shared_page(uint64_t virtual_address, int *writable);
unsigned int memory_shared_page_mappings(uint64_t physical_address);
void memory_reset_shared_page_mappings(uint64_t physical_address);
int memory_reserve_user(uint64_t address, size_t length);
int memory_load_to_user(uint64_t destination, const void *source, size_t length);
int memory_unmap_user(uint64_t address, size_t length);
int memory_protect_user(uint64_t address, size_t length, int protection);
int memory_copy_from_user(void *destination, uint64_t source, size_t length);
int memory_copy_to_user(uint64_t destination, const void *source, size_t length);
uint64_t memory_current_address_space(void);
uint64_t memory_kernel_address_space(void);
/* User page fault: lazily reserved page (not present) or copy-on-write. */
int memory_handle_user_write_fault(uint64_t address, uint64_t error);
int memory_create_address_space(uint64_t *address_space);
int memory_clone_address_space(uint64_t *address_space);
void memory_switch_address_space(uint64_t address_space);
void memory_clear_user_space(uint64_t address_space);
void memory_destroy_address_space(uint64_t address_space);

#endif
