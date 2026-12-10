#ifndef MAIOS_LINUX_ELF_H
#define MAIOS_LINUX_ELF_H

#include <stddef.h>
#include <stdint.h>

#define LINUX_ELF_STACK_SIZE (1024u * 1024u)
#define LINUX_ELF_STACK_TOP (MAIOS_USER_LIMIT - 4096u)

/* Runs an x86_64 Linux ELF image, including a PT_INTERP interpreter if present. */
int linux_elf_run(const void *image, size_t image_size,
                  const char *const arguments[], size_t argument_count);
/* 1 (e zera) se o último linux_elf_run/execve recusou um executável
 * dinâmico não-PIE de endereço baixo, que o maiOS não consegue carregar. */
int linux_elf_refused_fixed_dynamic(void);
int64_t linux_elf_execve(uint64_t path, uint64_t argv, uint64_t envp,
                         uint64_t *saved_registers);

#endif
