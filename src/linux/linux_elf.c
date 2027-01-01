#include <stddef.h>
#include <stdint.h>
#include "klock.h"
#include "ext4.h"
#include "linux_compat.h"
#include "linux_elf.h"
#include "linux_fs.h"
#include "linux_proc.h"
#include "linux_tmpfs.h"
#include "memory.h"
#include "scheduler.h"
#include "fslock.h"

extern void maios_linux_console_process_active(int active);

#define ELF_PT_LOAD 1u
#define ELF_PT_DYNAMIC 2u
#define ELF_PT_INTERP 3u
#define ELF_PF_X 1u
#define ELF_PF_W 2u
#define ELF_ET_EXEC 2u
#define ELF_ET_DYN 3u
#define ELF_EM_X86_64 62u
#define ELF_MAX_PROGRAM_HEADERS 64u
/* argv/envp do execve: o gcc passa dezenas de argumentos e variáveis longas
 * (COLLECT_GCC_OPTIONS) para cc1, as, collect2 e ld. */
#define EXEC_VECTOR_LIMIT 512u
#define EXEC_STRING_SPACE (256u * 1024u)
#define EXEC_PATH_MAX 512u
#define SCRIPT_LINE_MAX 256u /* linha "#!", como no Linux */
#define SCRIPT_DEPTH_MAX 5u
#define PAGE_SIZE 4096u
#define MAX_ELF_IMAGE (64u * 1024u * 1024u) /* cc1plus do gcc tem 51 MB */
#define MAIN_PIE_OFFSET 0x100000000ull
#define INTERP_PIE_OFFSET 0x200000000ull

typedef struct __attribute__((packed)) {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} elf64_header_t;

typedef struct __attribute__((packed)) {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} elf64_program_header_t;

typedef struct __attribute__((packed)) {
    int64_t tag;
    uint64_t value;
} elf64_dynamic_entry_t;

typedef struct {
    uint64_t bias, entry, phdr, highest_address;
    uint16_t phent, phnum;
    uint8_t has_dynamic;
} loaded_image_t;

static uint8_t syscall_stack[64u * 1024u] __attribute__((aligned(16)));
static uint8_t exec_image[MAX_ELF_IMAGE];

static int range_inside(uint64_t offset, uint64_t length, size_t total)
{
    return offset <= total && length <= (uint64_t)total - offset;
}

static uint64_t linux_at_hwcap(void)
{
    uint32_t eax = 1, ebx, ecx, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    return edx;
}

static int parse_elf(const void *image, size_t image_size,
                     const elf64_header_t **header_out,
                     const elf64_program_header_t **programs_out)
{
    if (!image || image_size < sizeof(elf64_header_t)) return 0;
    const elf64_header_t *header = image;
    if (header->ident[0] != 0x7f || header->ident[1] != 'E' ||
        header->ident[2] != 'L' || header->ident[3] != 'F' ||
        header->ident[4] != 2 || header->ident[5] != 1 ||
        header->ident[6] != 1 ||
        (header->type != ELF_ET_EXEC && header->type != ELF_ET_DYN) ||
        header->machine != ELF_EM_X86_64 || header->version != 1 ||
        header->ehsize != sizeof(*header) ||
        header->phentsize != sizeof(elf64_program_header_t) ||
        !header->phnum || header->phnum > ELF_MAX_PROGRAM_HEADERS ||
        !range_inside(header->phoff,
                      (uint64_t)header->phnum * header->phentsize, image_size))
        return 0;
    *header_out = header;
    *programs_out = (const elf64_program_header_t *)
                    ((const uint8_t *)image + header->phoff);
    return 1;
}

static int exec_is_prebased(const elf64_header_t *header,
                            const elf64_program_header_t *programs)
{
    for (uint16_t i = 0; i < header->phnum; ++i)
        if (programs[i].type == 1u && programs[i].vaddr < MAIOS_USER_BASE)
            return 0;
    return 1;
}

static int fixed_dynamic_refused;

int linux_elf_refused_fixed_dynamic(void)
{
    int refused = fixed_dynamic_refused;
    fixed_dynamic_refused = 0;
    return refused;
}

static int rebase_fixed_executable(const void **image, size_t image_size)
{
    const elf64_header_t *source_header;
    const elf64_program_header_t *source_programs;
    if (!parse_elf(*image, image_size, &source_header, &source_programs)) return 0;
    if (source_header->type != ELF_ET_EXEC ||
        exec_is_prebased(source_header, source_programs)) return 1;
    /* Um executável dinâmico não-PIE (o gcc do Arch, em 0x400000) tem endereços
     * absolutos no código e nas relocações que o ld.so aplica: mudar só os
     * segmentos de lugar o derruba (o ld.so escreve no endereço original, que
     * no maiOS é do kernel). Recusa com um motivo em vez do crash. */
    for (uint16_t i = 0; i < source_header->phnum; ++i)
        if (source_programs[i].type == ELF_PT_INTERP) {
            fixed_dynamic_refused = 1;
            return 0;
        }
    if (image_size > sizeof(exec_image)) return 0;
    const uint8_t *source = *image;
    for (size_t i = 0; i < image_size; ++i) exec_image[i] = source[i];

    elf64_header_t *header = (elf64_header_t *)exec_image;
    elf64_program_header_t *programs =
        (elf64_program_header_t *)(exec_image + header->phoff);
    if (header->entry > UINT64_MAX - MAIOS_USER_BASE) return 0;
    header->entry += MAIOS_USER_BASE;
    for (uint16_t i = 0; i < header->phnum; ++i) {
        elf64_program_header_t *ph = &programs[i];
        if (!ph->vaddr) continue;
        if (ph->vaddr > UINT64_MAX - MAIOS_USER_BASE ||
            ph->paddr > UINT64_MAX - MAIOS_USER_BASE) return 0;
        ph->vaddr += MAIOS_USER_BASE;
        ph->paddr += MAIOS_USER_BASE;
    }
    for (uint16_t i = 0; i < header->phnum; ++i) {
        const elf64_program_header_t *ph = &programs[i];
        if (ph->type != ELF_PT_DYNAMIC) continue;
        if (!range_inside(ph->offset, ph->filesz, image_size) ||
            ph->filesz % sizeof(elf64_dynamic_entry_t)) return 0;
        elf64_dynamic_entry_t *entries =
            (elf64_dynamic_entry_t *)(exec_image + ph->offset);
        size_t count = ph->filesz / sizeof(*entries);
        for (size_t j = 0; j < count && entries[j].tag != 0; ++j) {
            switch ((uint64_t)entries[j].tag) {
            case 3: case 4: case 5: case 6: case 7: case 12: case 13:
            case 17: case 23: case 25: case 26: case 32:
            case 0x6ffffef5ull: case 0x6ffffff0ull:
            case 0x6ffffffcull: case 0x6ffffffeull:
                if (entries[j].value > UINT64_MAX - MAIOS_USER_BASE) return 0;
                entries[j].value += MAIOS_USER_BASE;
                break;
            default:
                break;
            }
        }
    }
    *image = exec_image;
    return 1;
}

static int load_segments(const void *image, size_t image_size, uint64_t bias,
                         loaded_image_t *loaded)
{
    const uint8_t *bytes = image;
    const elf64_header_t *header;
    const elf64_program_header_t *programs;
    if (!parse_elf(image, image_size, &header, &programs)) return 0;
    loaded->bias = bias;
    loaded->entry = bias + header->entry;
    loaded->phdr = 0;
    loaded->highest_address = bias;
    loaded->phent = header->phentsize;
    loaded->phnum = header->phnum;
    loaded->has_dynamic = 0;
    int entry_is_executable = 0;
    uint64_t phdr_bytes = (uint64_t)header->phnum * header->phentsize;

    for (uint16_t i = 0; i < header->phnum; ++i) {
        const elf64_program_header_t *ph = &programs[i];
        if (ph->type == ELF_PT_DYNAMIC) loaded->has_dynamic = 1;
        if (ph->type != ELF_PT_LOAD) continue;
        if (ph->filesz > ph->memsz ||
            !range_inside(ph->offset, ph->filesz, image_size) ||
            ph->vaddr > UINT64_MAX - ph->memsz ||
            bias > UINT64_MAX - ph->vaddr - ph->memsz)
            return 0;
        uint64_t segment_start = bias + ph->vaddr;
        uint64_t segment_end = segment_start + ph->memsz;
        if (segment_start < MAIOS_USER_BASE ||
            segment_end > LINUX_ELF_STACK_TOP - LINUX_ELF_STACK_SIZE)
            return 0;
        uint64_t first = segment_start & ~(uint64_t)(PAGE_SIZE - 1);
        uint64_t end = (segment_end + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
        if (end < first) return 0;
        for (uint64_t address = first; address < end; address += PAGE_SIZE) {
            if (memory_user_page_mapped(address)) {
                if ((ph->flags & ELF_PF_W) &&
                    !memory_map_user_page(address, 0, 1)) return 0;
                continue;
            }
            uint64_t physical = memory_alloc_page();
            if (!physical || !memory_map_user_page(address, physical,
                                                    (ph->flags & ELF_PF_W) != 0))
                return 0;
        }
        if (ph->filesz &&
            !memory_load_to_user(segment_start, bytes + ph->offset,
                                 (size_t)ph->filesz)) return 0;
        if ((ph->flags & ELF_PF_X) && header->entry >= ph->vaddr &&
            header->entry - ph->vaddr < ph->memsz) entry_is_executable = 1;
        if (!loaded->phdr && header->phoff >= ph->offset &&
            header->phoff + phdr_bytes <= ph->offset + ph->filesz)
            loaded->phdr = segment_start + (header->phoff - ph->offset);
        if (segment_end > loaded->highest_address) loaded->highest_address = segment_end;
    }
    if (!entry_is_executable || !loaded->phdr ||
        !memory_user_page_mapped(loaded->entry)) return 0;
    return 1;
}

static int load_interpreter(const char *path, uint64_t *image_page,
                            uint32_t *image_size)
{
    static const char *const linux_loaders[] = {
        "/lib64/ld-linux-x86-64.so.2",
        "/lib/ld-linux-x86-64.so.2",
        "/usr/lib/ld-linux-x86-64.so.2"
    };
    static const char maios_loader[] = "/apps/netsurf/lib/ld-linux-x86-64.so.2";
    int use_maios_loader = 0;
    for (size_t i = 0; i < sizeof(linux_loaders) / sizeof(linux_loaders[0]); ++i) {
        size_t n = 0;
        while (path[n] && linux_loaders[i][n] && path[n] == linux_loaders[i][n]) ++n;
        if (!path[n] && !linux_loaders[i][n]) { use_maios_loader = 1; break; }
    }
    /* O LD_LIBRARY_PATH inicial põe a libc de /apps antes da de /usr/lib, e o
     * loader precisa ser o dela. Sem /apps, vale o que o programa pede. */
    if (!(use_maios_loader && ext4_read_start(maios_loader, image_size)) &&
        !ext4_read_start(path, image_size)) return 0;
    if (!*image_size || *image_size > MAX_ELF_IMAGE) {
        ext4_read_end();
        return 0;
    }
    uint8_t block[1024];
    uint32_t offset = 0;
    int ok = 1;
    for (uint32_t i = 0; offset < *image_size; ++i) {
        if (!ext4_read_block(i, block)) { ok = 0; break; }
        uint32_t count = *image_size - offset;
        if (count > sizeof(block)) count = sizeof(block);
        for (uint32_t j = 0; j < count; ++j) exec_image[offset + j] = block[j];
        offset += count;
    }
    ext4_read_end();
    if (!ok) return 0;
    /* Main image segments are already copied into user memory. Reuse the
     * staging buffer rather than requiring a large contiguous physical run. */
    *image_page = (uintptr_t)exec_image;
    return 1;
}

static uint64_t push_user_string(uint64_t *stack, const char *text, size_t length)
{
    *stack -= length;
    if (!memory_load_to_user(*stack, text, length)) return 0;
    return *stack;
}

static unsigned int session_owner, session_depth;

int linux_session_begin(void)
{
    scheduler_critical_enter();
    unsigned int task = task_current_id();
    int ok = !session_depth || session_owner == task;
    if (ok) { session_owner = task; ++session_depth; }
    scheduler_critical_leave();
    return ok;
}

void linux_session_end(void)
{
    scheduler_critical_enter();
    if (session_depth && session_owner == task_current_id()) --session_depth;
    scheduler_critical_leave();
}

int linux_elf_run(const void *image, size_t image_size,
                  const char *const arguments[], size_t argument_count)
{
    if (!linux_session_begin()) return -1;
    /* O fs lock protege exec_image (executável e interpretador) durante a
     * carga; é solto antes de descer para o modo usuário, senão ficaria preso
     * enquanto o programa roda. */
    fs_lock_enter();
    int fs_held = 1;
    uint64_t checkpoint = memory_checkpoint();
    uint64_t original_address_space = memory_current_address_space();
    int result = -1;
    linux_process_reset();
    linux_fs_set_executable_path(argument_count && arguments ? arguments[0] : 0);
    if (argument_count && arguments) linux_proc_exec(task_current_id(), arguments[0], arguments, argument_count);
    const elf64_header_t *header;
    const elf64_program_header_t *programs;
    if (!rebase_fixed_executable(&image, image_size)) goto done;
    if (!parse_elf(image, image_size, &header, &programs)) goto done;

    char interpreter_path[128];
    interpreter_path[0] = 0;
    for (uint16_t i = 0; i < header->phnum; ++i) {
        if (programs[i].type != ELF_PT_INTERP) continue;
        uint64_t offset = programs[i].offset, size = programs[i].filesz;
        if (!size || size > sizeof(interpreter_path) ||
            !range_inside(offset, size, image_size)) goto done;
        const char *path = (const char *)image + offset;
        size_t length = 0;
        while (length < size && path[length]) { interpreter_path[length] = path[length]; ++length; }
        if (length == size || !length) goto done;
        interpreter_path[length] = 0;
        break;
    }

    uint64_t main_bias = header->type == ELF_ET_EXEC ?
                         (exec_is_prebased(header, programs) ? 0 : MAIOS_USER_BASE) :
                         MAIOS_USER_BASE + MAIN_PIE_OFFSET;
    loaded_image_t main_image;
    if (!load_segments(image, image_size, main_bias, &main_image)) goto done;
    if (!interpreter_path[0] && main_image.has_dynamic &&
        header->type != ELF_ET_DYN) goto done;

    uint64_t launch_entry = main_image.entry;
    uint64_t interpreter_base = 0;
    uint64_t highest_address = main_image.highest_address;
    if (interpreter_path[0]) {
        uint64_t interp_page;
        uint32_t interp_size;
        if (!load_interpreter(interpreter_path, &interp_page, &interp_size)) goto done;
        const elf64_header_t *interp_header;
        const elf64_program_header_t *interp_programs;
        if (!parse_elf((const void *)(uintptr_t)interp_page, interp_size,
                       &interp_header, &interp_programs) ||
            interp_header->type != ELF_ET_DYN) goto done;
        for (uint16_t i = 0; i < interp_header->phnum; ++i)
            if (interp_programs[i].type == ELF_PT_INTERP) goto done;
        interpreter_base = MAIOS_USER_BASE + INTERP_PIE_OFFSET;
        loaded_image_t interpreter_image;
        if (!load_segments((const void *)(uintptr_t)interp_page, interp_size,
                           interpreter_base, &interpreter_image)) goto done;
        launch_entry = interpreter_image.entry;
        if (interpreter_image.highest_address > highest_address)
            highest_address = interpreter_image.highest_address;
    }

    uint64_t stack_top = LINUX_ELF_STACK_TOP;
    uint64_t stack_bottom = stack_top - LINUX_ELF_STACK_SIZE;
    for (uint64_t address = stack_bottom; address < stack_top; address += PAGE_SIZE) {
        uint64_t physical = memory_alloc_page();
        if (!physical || !memory_map_user_page(address, physical, 1)) goto done;
    }
    uint64_t user_stack = stack_top;
    static const char env_term[] = "TERM=vt100";
    static const char env_home[] = "HOME=/";
    static const char env_path[] = "PATH=/bin:/usr/bin";
    /* The console decodes UTF-8 and the keyboard sends it (ABNT2 accents). */
    static const char env_lang[] = "LANG=C.UTF-8";
    static const char env_library_path[] =
        "LD_LIBRARY_PATH=/apps/firefox:/apps/firefox/lib:/apps/netsurf/lib:/usr/lib:/lib";
    if (!argument_count || !arguments || argument_count > 16) goto done;
    uint64_t argv_pointers[16];
    for (size_t i = argument_count; i > 0; --i) {
        const char *argument = arguments[i - 1];
        size_t length = 0;
        while (argument[length] && length < 127) ++length;
        if (argument[length]) goto done;
        argv_pointers[i - 1] = push_user_string(&user_stack, argument, length + 1);
        if (!argv_pointers[i - 1]) goto done;
    }
    uint64_t execfn_ptr = argv_pointers[0];
    uint64_t path_ptr = push_user_string(&user_stack, env_path, sizeof(env_path));
    uint64_t home_ptr = push_user_string(&user_stack, env_home, sizeof(env_home));
    uint64_t term_ptr = push_user_string(&user_stack, env_term, sizeof(env_term));
    uint64_t lang_ptr = push_user_string(&user_stack, env_lang, sizeof(env_lang));
    uint64_t library_path_ptr = push_user_string(&user_stack, env_library_path,
                                                  sizeof(env_library_path));
    uint64_t random_bytes[2];
    uint32_t tsc_low, tsc_high;
    __asm__ volatile("rdtsc" : "=a"(tsc_low), "=d"(tsc_high));
    random_bytes[0] = ((uint64_t)tsc_high << 32) | tsc_low;
    random_bytes[1] = random_bytes[0] ^ (uint64_t)(uintptr_t)image ^ header->entry;
    user_stack -= sizeof(random_bytes);
    uint64_t random_ptr = user_stack;
    if (!memory_load_to_user(random_ptr, random_bytes, sizeof(random_bytes)) ||
        !execfn_ptr || !path_ptr || !home_ptr || !term_ptr || !lang_ptr || !library_path_ptr) goto done;

    uint64_t words[64];
    size_t word_count = 0;
#define PUSH_WORD(value) do { words[word_count++] = (uint64_t)(value); } while (0)
    PUSH_WORD(argument_count); /* argc */
    for (size_t i = 0; i < argument_count; ++i) PUSH_WORD(argv_pointers[i]);
    PUSH_WORD(0); /* argv terminator */
    PUSH_WORD(library_path_ptr); PUSH_WORD(term_ptr); PUSH_WORD(home_ptr);
    PUSH_WORD(path_ptr); PUSH_WORD(lang_ptr); PUSH_WORD(0); /* envp */
    PUSH_WORD(3); PUSH_WORD(main_image.phdr); /* AT_PHDR */
    PUSH_WORD(4); PUSH_WORD(main_image.phent); /* AT_PHENT */
    PUSH_WORD(5); PUSH_WORD(main_image.phnum); /* AT_PHNUM */
    PUSH_WORD(6); PUSH_WORD(PAGE_SIZE); /* AT_PAGESZ */
    PUSH_WORD(7); PUSH_WORD(interpreter_base); /* AT_BASE */
    PUSH_WORD(8); PUSH_WORD(0); /* AT_FLAGS */
    PUSH_WORD(9); PUSH_WORD(main_image.entry); /* AT_ENTRY */
    PUSH_WORD(16); PUSH_WORD(linux_at_hwcap()); /* AT_HWCAP */
    PUSH_WORD(17); PUSH_WORD(100); /* AT_CLKTCK */
    PUSH_WORD(11); PUSH_WORD(0); /* AT_UID */
    PUSH_WORD(12); PUSH_WORD(0); /* AT_EUID */
    PUSH_WORD(13); PUSH_WORD(0); /* AT_GID */
    PUSH_WORD(14); PUSH_WORD(0); /* AT_EGID */
    PUSH_WORD(23); PUSH_WORD(0); /* AT_SECURE */
    PUSH_WORD(25); PUSH_WORD(random_ptr); /* AT_RANDOM */
    PUSH_WORD(26); PUSH_WORD(0); /* AT_HWCAP2: no kernel-enabled extensions */
    PUSH_WORD(31); PUSH_WORD(execfn_ptr); /* AT_EXECFN */
    PUSH_WORD(0); PUSH_WORD(0); /* AT_NULL */
#undef PUSH_WORD
    user_stack = (user_stack - word_count * sizeof(uint64_t)) & ~0xfull;
    if (!memory_load_to_user(user_stack, words, word_count * sizeof(uint64_t))) goto done;

    linux_set_program_break(highest_address);
    linux_set_kernel_stack((uint64_t)(uintptr_t)(syscall_stack + sizeof(syscall_stack)));
    maios_linux_console_process_active(1);
    fs_lock_leave();
    fs_held = 0;
    /* Código de usuário roda sem o kernel lock (ver klock.h); as syscalls o
     * pegam de novo. A profundidade volta quando o processo termina. */
    uint32_t lock_depth = kernel_lock_release_all();
    result = linux_enter_user(launch_entry, user_stack,
                              (uint64_t)(uintptr_t)(syscall_stack + sizeof(syscall_stack)));
    kernel_lock_reacquire(lock_depth);
    maios_linux_console_process_active(0);

done:
    if (fs_held) fs_lock_leave();
    linux_process_reset();
    uint64_t final_address_space = memory_current_address_space();
    if (final_address_space != original_address_space) {
        memory_switch_address_space(original_address_space);
        task_set_current_address_space(original_address_space);
        if (final_address_space != memory_kernel_address_space())
            memory_destroy_address_space(final_address_space);
    }
    memory_reset_user(checkpoint);
    linux_session_end();
    return result;
}

static int user_string_copy(uint64_t source, char *destination, size_t capacity)
{
    if (!source || !capacity) return 0;
    for (size_t i = 0; i < capacity; ++i) {
        if (!memory_copy_from_user(&destination[i], source + i, 1)) return 0;
        if (!destination[i]) return (int)i + 1;
    }
    return 0;
}

/* Cópias do argv/envp no kernel, todas num só espaço (estático: o execve
 * roda com o fs lock, e a pilha da thread tem só 64 KiB). */
static char exec_strings[EXEC_STRING_SPACE];
static size_t exec_strings_used;
static const char *exec_arguments[EXEC_VECTOR_LIMIT], *exec_environment[EXEC_VECTOR_LIMIT];
static uint64_t exec_argv_addresses[EXEC_VECTOR_LIMIT], exec_env_addresses[EXEC_VECTOR_LIMIT];
static uint64_t exec_words[2u * EXEC_VECTOR_LIMIT + 64u];

static int user_vector_copy(uint64_t source, const char *strings[EXEC_VECTOR_LIMIT], size_t *count)
{
    *count = 0;
    if (!source) return 1;
    for (size_t i = 0; i < EXEC_VECTOR_LIMIT; ++i) {
        uint64_t pointer;
        if (!memory_copy_from_user(&pointer, source + i * sizeof(uint64_t),
                                   sizeof(uint64_t))) return 0;
        if (!pointer) { *count = i; return 1; }
        int length = user_string_copy(pointer, exec_strings + exec_strings_used,
                                      EXEC_STRING_SPACE - exec_strings_used);
        if (!length) return 0;
        strings[i] = exec_strings + exec_strings_used;
        exec_strings_used += (size_t)length;
    }
    return 0;
}

/* Lê o arquivo inteiro para exec_image. 0 ou -errno. */
static int exec_load_file(const char *path, uint32_t *size)
{
    linux_exec_file_t file;
    int error = linux_fs_exec_lookup(path, &file);
    if (error) return error;
    if (file.node) {
        *size = tmpfs_size(file.node);
        if (!*size || *size > MAX_ELF_IMAGE) return -8;
        tmpfs_load(file.node, 0, exec_image, *size);
        return 0;
    }
    if (!ext4_inode_read_start(file.inode, size)) return -5;
    if (!*size || *size > MAX_ELF_IMAGE) { ext4_read_end(); return -8; }
    uint8_t block[1024];
    for (uint32_t offset = 0; offset < *size; offset += sizeof(block)) {
        if (!ext4_read_block(offset / sizeof(block), block)) { ext4_read_end(); return -5; }
        uint32_t count = *size - offset;
        if (count > sizeof(block)) count = sizeof(block);
        for (uint32_t i = 0; i < count; ++i) exec_image[offset + i] = block[i];
    }
    ext4_read_end();
    return 0;
}

static const char *exec_string_add(const char *text)
{
    size_t length = 0;
    while (text[length]) ++length;
    if (++length > EXEC_STRING_SPACE - exec_strings_used) return 0;
    char *copy = exec_strings + exec_strings_used;
    for (size_t i = 0; i < length; ++i) copy[i] = text[i];
    exec_strings_used += length;
    return copy;
}

static int script_blank(char c) { return c == ' ' || c == '\t'; }

/* exec_image tem um script ("#!INTERPRETADOR [ARGUMENTO]"): troca o argv por
 * INTERPRETADOR [ARGUMENTO] SCRIPT argv[1..] e path pelo interpretador. Como no
 * Linux, o resto da linha é um argumento só. 0 ou -errno. */
static int exec_script_arguments(uint32_t image_size, char path[EXEC_PATH_MAX],
                                 const char *arguments[EXEC_VECTOR_LIMIT], size_t *argument_count)
{
    char line[SCRIPT_LINE_MAX];
    size_t length = 0;
    int complete = 0;
    for (uint32_t i = 2; i < SCRIPT_LINE_MAX; ++i) {
        if (i >= image_size || exec_image[i] == '\n' || !exec_image[i]) { complete = 1; break; }
        line[length++] = (char)exec_image[i];
    }
    while (length && script_blank(line[length - 1])) --length;
    line[length] = 0;

    char *interpreter = line;
    while (script_blank(*interpreter)) ++interpreter;
    char *option = interpreter;
    while (*option && !script_blank(*option)) ++option;
    /* Sem interpretador, ou com o caminho dele cortado pelo limite da linha. */
    if (!*interpreter || (!*option && !complete)) return -8;
    if (*option) {
        *option++ = 0;
        while (script_blank(*option)) ++option;
    }

    size_t prefix = *option ? 3 : 2; /* no lugar do argv[0] */
    size_t kept = *argument_count ? *argument_count - 1 : 0;
    if (prefix + kept >= EXEC_VECTOR_LIMIT) return -7;
    const char *script = exec_string_add(path);
    const char *program = exec_string_add(interpreter);
    const char *argument = exec_string_add(option);
    if (!script || !program || !argument) return -7;
    for (size_t i = kept; i > 0; --i) arguments[prefix + i - 1] = arguments[i];
    arguments[0] = program;
    if (prefix == 3) arguments[1] = argument;
    arguments[prefix - 1] = script;
    *argument_count = prefix + kept;
    size_t i = 0;
    do path[i] = interpreter[i]; while (interpreter[i++]);
    return 0;
}

static int64_t linux_elf_execve_unlocked(uint64_t user_path, uint64_t user_argv,
                         uint64_t user_envp, uint64_t *saved_registers)
{
    if (!saved_registers) return -14;
    static char path[EXEC_PATH_MAX];
    const char **arguments = exec_arguments, **environment = exec_environment;
    size_t argument_count, environment_count;
    exec_strings_used = 0;
    if (!user_string_copy(user_path, path, sizeof(path))) return -36;
    if (!user_vector_copy(user_argv, arguments, &argument_count) ||
        !user_vector_copy(user_envp, environment, &environment_count))
        return -7;
    const char *filename = exec_string_add(path); /* AT_EXECFN: o script, não o interpretador */
    if (!filename) return -7;

    scheduler_critical_enter();
    uint32_t image_size = 0;
    int error;
    for (unsigned int depth = 0;; ++depth) {
        error = exec_load_file(path, &image_size);
        if (error || image_size < 2 || exec_image[0] != '#' || exec_image[1] != '!') break;
        error = depth < SCRIPT_DEPTH_MAX ?
                exec_script_arguments(image_size, path, arguments, &argument_count) : -40;
        if (error) break;
    }
    if (error) {
        scheduler_critical_leave();
        return error;
    }
    const elf64_header_t *header;
    const elf64_program_header_t *programs;
    if (!parse_elf(exec_image, image_size, &header, &programs)) {
        scheduler_critical_leave();
        return -8;
    }
    if (header->type == ELF_ET_EXEC && !exec_is_prebased(header, programs)) {
        /* Não-PIE de endereço baixo: ver rebase_fixed_executable. */
        for (uint16_t i = 0; i < header->phnum; ++i)
            if (programs[i].type == ELF_PT_INTERP) {
                scheduler_critical_leave();
                return -8;
            }
    }
    char interpreter_path[128] = {0};
    for (uint16_t i = 0; i < header->phnum; ++i) {
        if (programs[i].type != ELF_PT_INTERP) continue;
        if (!programs[i].filesz || programs[i].filesz > sizeof(interpreter_path) ||
            !range_inside(programs[i].offset, programs[i].filesz, image_size)) {
            scheduler_critical_leave(); return -8;
        }
        const char *name = (const char *)exec_image + programs[i].offset;
        size_t n = 0;
        while (n < programs[i].filesz && name[n]) { interpreter_path[n] = name[n]; ++n; }
        if (n == programs[i].filesz || !n) { scheduler_critical_leave(); return -8; }
        interpreter_path[n] = 0;
        break;
    }

    uint64_t original_space = memory_current_address_space(), staged_space = 0;
    if (!memory_create_address_space(&staged_space)) {
        scheduler_critical_leave(); return -12;
    }
    memory_switch_address_space(staged_space);
    uint64_t bias = header->type == ELF_ET_EXEC ?
                    (exec_is_prebased(header, programs) ? 0 : MAIOS_USER_BASE) :
                    MAIOS_USER_BASE + MAIN_PIE_OFFSET;
    loaded_image_t main_image;
    uint64_t launch_entry = 0, interpreter_base = 0, highest_address = 0;
    uint64_t interpreter_page = 0;
    uint32_t interpreter_size = 0;
    int ok = load_segments(exec_image, image_size, bias, &main_image);
    if (!ok || (!interpreter_path[0] && main_image.has_dynamic &&
                header->type != ELF_ET_DYN)) goto exec_failed;

    launch_entry = main_image.entry;
    highest_address = main_image.highest_address;
    if (interpreter_path[0]) {
        if (!load_interpreter(interpreter_path, &interpreter_page, &interpreter_size))
            goto exec_failed;
        const elf64_header_t *interpreter_header;
        const elf64_program_header_t *interpreter_programs;
        if (!parse_elf((const void *)(uintptr_t)interpreter_page, interpreter_size,
                       &interpreter_header, &interpreter_programs) ||
            interpreter_header->type != ELF_ET_DYN) goto exec_failed;
        for (uint16_t i = 0; i < interpreter_header->phnum; ++i)
            if (interpreter_programs[i].type == ELF_PT_INTERP) goto exec_failed;
        interpreter_base = MAIOS_USER_BASE + INTERP_PIE_OFFSET;
        loaded_image_t interpreter_image;
        if (!load_segments((const void *)(uintptr_t)interpreter_page, interpreter_size,
                           interpreter_base, &interpreter_image)) goto exec_failed;
        launch_entry = interpreter_image.entry;
        if (interpreter_image.highest_address > highest_address)
            highest_address = interpreter_image.highest_address;
        interpreter_page = 0;
    }

    uint64_t stack_top = LINUX_ELF_STACK_TOP;
    uint64_t stack_bottom = stack_top - LINUX_ELF_STACK_SIZE;
    for (uint64_t address = stack_bottom; address < stack_top; address += PAGE_SIZE) {
        uint64_t physical = memory_alloc_page();
        if (!physical || !memory_map_user_page(address, physical, 1)) goto exec_failed;
    }
    uint64_t user_stack = stack_top;
    uint64_t *argv_addresses = exec_argv_addresses, *env_addresses = exec_env_addresses;
    for (size_t i = argument_count; i > 0; --i) {
        size_t length = 0; while (arguments[i - 1][length]) ++length;
        argv_addresses[i - 1] = push_user_string(&user_stack, arguments[i - 1], length + 1);
        if (!argv_addresses[i - 1]) goto exec_failed;
    }
    for (size_t i = environment_count; i > 0; --i) {
        size_t length = 0; while (environment[i - 1][length]) ++length;
        env_addresses[i - 1] = push_user_string(&user_stack, environment[i - 1], length + 1);
        if (!env_addresses[i - 1]) goto exec_failed;
    }
    size_t filename_length = 0; while (filename[filename_length]) ++filename_length;
    uint64_t execfn = push_user_string(&user_stack, filename, filename_length + 1);
    if (!execfn) goto exec_failed;
    uint64_t random_values[2];
    uint32_t random_low, random_high;
    __asm__ volatile("rdtsc" : "=a"(random_low), "=d"(random_high));
    random_values[0] = ((uint64_t)random_high << 32) | random_low;
    random_values[1] = random_values[0] ^ (uint64_t)(uintptr_t)exec_image ^ header->entry;
    user_stack -= sizeof(random_values);
    uint64_t random_ptr = user_stack;
    if (!memory_load_to_user(random_ptr, random_values, sizeof(random_values))) goto exec_failed;

    uint64_t *words = exec_words; size_t word_count = 0;
#define EXEC_PUSH(value) do { words[word_count++] = (uint64_t)(value); } while (0)
    EXEC_PUSH(argument_count);
    for (size_t i = 0; i < argument_count; ++i) EXEC_PUSH(argv_addresses[i]);
    EXEC_PUSH(0);
    for (size_t i = 0; i < environment_count; ++i) EXEC_PUSH(env_addresses[i]);
    EXEC_PUSH(0);
    EXEC_PUSH(3); EXEC_PUSH(main_image.phdr);
    EXEC_PUSH(4); EXEC_PUSH(main_image.phent);
    EXEC_PUSH(5); EXEC_PUSH(main_image.phnum);
    EXEC_PUSH(6); EXEC_PUSH(PAGE_SIZE);
    EXEC_PUSH(7); EXEC_PUSH(interpreter_base);
    EXEC_PUSH(9); EXEC_PUSH(main_image.entry);
    EXEC_PUSH(16); EXEC_PUSH(linux_at_hwcap()); /* AT_HWCAP */
    EXEC_PUSH(17); EXEC_PUSH(100); /* AT_CLKTCK */
    EXEC_PUSH(23); EXEC_PUSH(0); /* AT_SECURE */
    EXEC_PUSH(25); EXEC_PUSH(random_ptr);
    EXEC_PUSH(26); EXEC_PUSH(0); /* AT_HWCAP2 */
    EXEC_PUSH(31); EXEC_PUSH(execfn);
    EXEC_PUSH(0); EXEC_PUSH(0);
#undef EXEC_PUSH
    user_stack = (user_stack - word_count * sizeof(uint64_t)) & ~0xfull;
    if (!memory_load_to_user(user_stack, words, word_count * sizeof(uint64_t))) goto exec_failed;

    /* Daqui em diante o execve não falha mais. */
    memory_switch_address_space(original_space);
    linux_process_exec_stop_threads();
    memory_switch_address_space(staged_space);
    task_set_current_address_space(staged_space);
    linux_process_set_address_space(staged_space);
    if (original_space == memory_kernel_address_space())
        memory_clear_user_space(original_space);
    else
        memory_destroy_address_space(original_space);
    linux_set_program_break(highest_address);
    linux_exec_set_state(user_stack);
    linux_fs_set_executable_path(path);
    linux_proc_exec(task_current_id(), filename, arguments, argument_count);
    for (unsigned int i = 0; i < 15; ++i) saved_registers[i] = 0;
    saved_registers[12] = launch_entry;
    saved_registers[4] = 0x202;
    scheduler_critical_leave();
    return 0;

exec_failed:
    memory_switch_address_space(original_space);
    memory_destroy_address_space(staged_space);
    scheduler_critical_leave();
    return -8;
}

/* exec_image é um buffer único preenchido por várias leituras ext4 seguidas
 * (executável e interpretador): o fs lock fica com a tarefa até o fim. */
int64_t linux_elf_execve(uint64_t user_path, uint64_t user_argv,
                         uint64_t user_envp, uint64_t *saved_registers)
{
    fs_lock_enter();
    int64_t result = linux_elf_execve_unlocked(user_path, user_argv, user_envp, saved_registers);
    fs_lock_leave();
    return result;
}
