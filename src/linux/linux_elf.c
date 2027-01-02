#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "klock.h"
#include "ext4.h"
#include "linux_compat.h"
#include "linux_console.h"
#include "linux_elf.h"
#include "linux_fs.h"
#include "linux_proc.h"
#include "linux_tmpfs.h"
#include "memory.h"
#include "scheduler.h"
#include "fslock.h"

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

typedef struct {
    uint64_t bias, entry, phdr, highest_address;
    uint16_t phent, phnum;
    uint8_t has_dynamic;
} loaded_image_t;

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

/* Põe na área de usuário um executável estático de endereço baixo, em exec_image. */
static int rebase_fixed_executable(size_t image_size)
{
    const elf64_header_t *source_header;
    const elf64_program_header_t *source_programs;
    if (!parse_elf(exec_image, image_size, &source_header, &source_programs)) return 0;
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
    elf64_header_t *header = (elf64_header_t *)exec_image;
    elf64_program_header_t *programs = (elf64_program_header_t *)(exec_image + header->phoff);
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

/* Lê o interpretador para exec_image: os segmentos do executável já foram
 * copiados. */
static int load_interpreter(const char *path, uint32_t *image_size)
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
    return ok;
}

static uint64_t push_user_string(uint64_t *stack, const char *text, size_t length)
{
    *stack -= length;
    if (!memory_load_to_user(*stack, text, length)) return 0;
    return *stack;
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

/* Lê o arquivo inteiro para exec_image. any_mode dispensa a permissão de
 * execução (comando run). 0 ou -errno. */
static int exec_load_file(const char *path, int any_mode, uint32_t *size)
{
    linux_exec_file_t file;
    int error = linux_fs_exec_lookup(path, any_mode, &file);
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

/* Um programa a carregar: o argv e o ambiente já estão em exec_arguments e
 * exec_environment. */
typedef struct {
    char path[EXEC_PATH_MAX];  /* vira o interpretador, num script */
    const char *filename;      /* AT_EXECFN: o script, não o interpretador */
    size_t argument_count, environment_count;
    uint32_t image_size;       /* já em exec_image, ou 0: ler path */
    int any_mode, script;
    uint64_t address_space, entry, stack, program_break; /* resultado */
} exec_program_t;
static exec_program_t exec_program;

/* Carrega o programa num espaço de endereços novo, com o fs lock e em seção
 * crítica. 0 ou -errno. */
static int exec_program_load(exec_program_t *program)
{
    for (unsigned int depth = 0; !program->image_size; ++depth) {
        uint32_t size = 0;
        int error = exec_load_file(program->path, program->any_mode && !depth, &size);
        if (error) return error;
        if (size < 2 || exec_image[0] != '#' || exec_image[1] != '!') { program->image_size = size; break; }
        error = depth < SCRIPT_DEPTH_MAX ?
                exec_script_arguments(size, program->path, exec_arguments, &program->argument_count) : -40;
        if (error) return error;
        program->script = 1;
        /* "#!/usr/bin/env NOME" sem o coreutils: NOME de /usr/bin. */
        linux_exec_file_t file;
        static const char directory[] = "/usr/bin/";
        if (strcmp(program->path, "/usr/bin/env") == 0 && exec_arguments[1][0] != '-' &&
            !strchr(exec_arguments[1], ' ') && !strchr(exec_arguments[1], '/') && program->argument_count > 2 &&
            linux_fs_exec_lookup(program->path, 0, &file) == -2) {
            memcpy(program->path, directory, sizeof(directory));
            strcpy(program->path + sizeof(directory) - 1, exec_arguments[1]);
            for (size_t i = 1; i + 1 < program->argument_count; ++i) exec_arguments[i] = exec_arguments[i + 1];
            --program->argument_count;
        }
    }
    const elf64_header_t *header;
    const elf64_program_header_t *programs;
    if (!rebase_fixed_executable(program->image_size) ||
        !parse_elf(exec_image, program->image_size, &header, &programs)) return -8;
    char interpreter_path[128] = {0};
    for (uint16_t i = 0; i < header->phnum; ++i) {
        if (programs[i].type != ELF_PT_INTERP) continue;
        if (!programs[i].filesz || programs[i].filesz > sizeof(interpreter_path) ||
            !range_inside(programs[i].offset, programs[i].filesz, program->image_size)) return -8;
        const char *name = (const char *)exec_image + programs[i].offset;
        size_t n = 0;
        while (n < programs[i].filesz && name[n]) { interpreter_path[n] = name[n]; ++n; }
        if (n == programs[i].filesz || !n) return -8;
        interpreter_path[n] = 0;
        break;
    }

    uint64_t original_space = memory_current_address_space(), staged_space = 0;
    if (!memory_create_address_space(&staged_space)) return -12;
    memory_switch_address_space(staged_space);
    uint64_t bias = header->type == ELF_ET_EXEC ? 0 : MAIOS_USER_BASE + MAIN_PIE_OFFSET;
    loaded_image_t main_image;
    uint64_t launch_entry = 0, interpreter_base = 0, highest_address = 0;
    int dynamic_type = header->type == ELF_ET_DYN;
    int ok = load_segments(exec_image, program->image_size, bias, &main_image);
    if (!ok || (!interpreter_path[0] && main_image.has_dynamic && !dynamic_type)) goto failed;

    launch_entry = main_image.entry;
    highest_address = main_image.highest_address;
    if (interpreter_path[0]) {
        uint32_t interpreter_size = 0;
        if (!load_interpreter(interpreter_path, &interpreter_size) ||
            !parse_elf(exec_image, interpreter_size, &header, &programs) ||
            header->type != ELF_ET_DYN) goto failed;
        for (uint16_t i = 0; i < header->phnum; ++i)
            if (programs[i].type == ELF_PT_INTERP) goto failed;
        interpreter_base = MAIOS_USER_BASE + INTERP_PIE_OFFSET;
        loaded_image_t interpreter_image;
        if (!load_segments(exec_image, interpreter_size, interpreter_base, &interpreter_image)) goto failed;
        launch_entry = interpreter_image.entry;
        if (interpreter_image.highest_address > highest_address)
            highest_address = interpreter_image.highest_address;
    }

    uint64_t stack_top = LINUX_ELF_STACK_TOP;
    uint64_t stack_bottom = stack_top - LINUX_ELF_STACK_SIZE;
    for (uint64_t address = stack_bottom; address < stack_top; address += PAGE_SIZE) {
        uint64_t physical = memory_alloc_page();
        if (!physical || !memory_map_user_page(address, physical, 1)) goto failed;
    }
    uint64_t user_stack = stack_top;
    const char **arguments = exec_arguments, **environment = exec_environment;
    size_t argument_count = program->argument_count, environment_count = program->environment_count;
    const char *filename = program->filename;
    uint64_t *argv_addresses = exec_argv_addresses, *env_addresses = exec_env_addresses;
    for (size_t i = argument_count; i > 0; --i) {
        size_t length = 0; while (arguments[i - 1][length]) ++length;
        argv_addresses[i - 1] = push_user_string(&user_stack, arguments[i - 1], length + 1);
        if (!argv_addresses[i - 1]) goto failed;
    }
    for (size_t i = environment_count; i > 0; --i) {
        size_t length = 0; while (environment[i - 1][length]) ++length;
        env_addresses[i - 1] = push_user_string(&user_stack, environment[i - 1], length + 1);
        if (!env_addresses[i - 1]) goto failed;
    }
    size_t filename_length = 0; while (filename[filename_length]) ++filename_length;
    uint64_t execfn = push_user_string(&user_stack, filename, filename_length + 1);
    if (!execfn) goto failed;
    uint64_t random_values[2];
    uint32_t random_low, random_high;
    __asm__ volatile("rdtsc" : "=a"(random_low), "=d"(random_high));
    random_values[0] = ((uint64_t)random_high << 32) | random_low;
    random_values[1] = random_values[0] ^ (uint64_t)(uintptr_t)exec_image ^ header->entry;
    user_stack -= sizeof(random_values);
    uint64_t random_ptr = user_stack;
    if (!memory_load_to_user(random_ptr, random_values, sizeof(random_values))) goto failed;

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
    EXEC_PUSH(11); EXEC_PUSH(0); /* AT_UID */
    EXEC_PUSH(12); EXEC_PUSH(0); /* AT_EUID */
    EXEC_PUSH(13); EXEC_PUSH(0); /* AT_GID */
    EXEC_PUSH(14); EXEC_PUSH(0); /* AT_EGID */
    EXEC_PUSH(23); EXEC_PUSH(0); /* AT_SECURE */
    EXEC_PUSH(25); EXEC_PUSH(random_ptr);
    EXEC_PUSH(26); EXEC_PUSH(0); /* AT_HWCAP2 */
    EXEC_PUSH(31); EXEC_PUSH(execfn);
    EXEC_PUSH(0); EXEC_PUSH(0);
#undef EXEC_PUSH
    user_stack = (user_stack - word_count * sizeof(uint64_t)) & ~0xfull;
    if (!memory_load_to_user(user_stack, words, word_count * sizeof(uint64_t))) goto failed;

    memory_switch_address_space(original_space);
    program->address_space = staged_space;
    program->entry = launch_entry;
    program->stack = user_stack;
    program->program_break = highest_address;
    return 0;

failed:
    memory_switch_address_space(original_space);
    memory_destroy_address_space(staged_space);
    return -8;
}

static int64_t linux_elf_execve_unlocked(uint64_t user_path, uint64_t user_argv,
                         uint64_t user_envp, uint64_t *saved_registers)
{
    if (!saved_registers) return -14;
    exec_program_t *program = &exec_program;
    program->image_size = 0;
    program->any_mode = program->script = 0;
    exec_strings_used = 0;
    if (!user_string_copy(user_path, program->path, sizeof(program->path))) return -36;
    if (!user_vector_copy(user_argv, exec_arguments, &program->argument_count) ||
        !user_vector_copy(user_envp, exec_environment, &program->environment_count))
        return -7;
    program->filename = exec_string_add(program->path);
    if (!program->filename) return -7;

    scheduler_critical_enter();
    int error = exec_program_load(program);
    if (error) {
        scheduler_critical_leave();
        return error;
    }
    /* Daqui em diante o execve não falha mais. */
    uint64_t original_space = memory_current_address_space();
    linux_process_exec_stop_threads();
    memory_switch_address_space(program->address_space);
    task_set_current_address_space(program->address_space);
    linux_process_set_address_space(program->address_space);
    memory_destroy_address_space(original_space);
    linux_set_program_break(program->program_break);
    linux_exec_set_state(program->stack);
    linux_fs_set_executable_path(program->path);
    linux_proc_exec(task_current_id(), program->filename, exec_arguments, program->argument_count);
    for (unsigned int i = 0; i < 15; ++i) saved_registers[i] = 0;
    saved_registers[12] = program->entry;
    saved_registers[4] = 0x202;
    scheduler_critical_leave();
    return 0;
}

static int64_t linux_launch_unlocked(const linux_launch_t *launch)
{
    static const char *const environment[] = {
        "LD_LIBRARY_PATH=/apps/firefox:/apps/firefox/lib:/apps/netsurf/lib:/usr/lib:/lib",
        /* The console decodes UTF-8 and the keyboard sends it (ABNT2 accents). */
        "TERM=vt100", "HOME=/", "PATH=/bin:/usr/bin", "LANG=C.UTF-8"
    };
    if (!launch->argument_count || launch->argument_count >= EXEC_VECTOR_LIMIT) return -7;
    exec_program_t *program = &exec_program;
    program->any_mode = 1;
    program->script = 0;
    program->image_size = 0;
    program->argument_count = launch->argument_count;
    exec_strings_used = 0;
    for (size_t i = 0; i < launch->argument_count; ++i)
        if (!(exec_arguments[i] = exec_string_add(launch->arguments[i]))) return -7;
    program->environment_count = sizeof(environment) / sizeof(environment[0]);
    for (size_t i = 0; i < program->environment_count; ++i) exec_environment[i] = environment[i];
    program->filename = exec_arguments[0];
    size_t length = strlen(program->filename);
    if (length >= sizeof(program->path)) return -36;
    memcpy(program->path, program->filename, length + 1u);
    if (launch->image) {
        if (!launch->image_size || launch->image_size > sizeof(exec_image)) return -8;
        memcpy(exec_image, launch->image, launch->image_size);
        program->image_size = (uint32_t)launch->image_size;
    }
    char directory[EXEC_PATH_MAX];
    if (!ext4_pwd(directory, sizeof(directory))) strcpy(directory, "/");

    scheduler_critical_enter();
    int64_t result = exec_program_load(program);
    if (!result) {
        result = linux_process_start(&(linux_start_t){
            .launch = launch, .arguments = exec_arguments, .argument_count = program->argument_count,
            .path = program->path, .directory = directory, .address_space = program->address_space,
            .entry = program->entry, .stack = program->stack, .program_break = program->program_break });
        if (result < 0) memory_destroy_address_space(program->address_space);
    }
    scheduler_critical_leave();
    return result;
}

int linux_launch_script(void) { return exec_program.script; }

int64_t linux_launch(const linux_launch_t *launch)
{
    fs_lock_enter();
    int64_t result = linux_launch_unlocked(launch);
    fs_lock_leave();
    return result;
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
