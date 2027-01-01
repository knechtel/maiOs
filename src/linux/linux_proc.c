/* /proc e /sys/devices/system/cpu (ver linux_proc.h). */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "linux_compat.h"
#include "linux_elf.h"
#include "linux_fs.h"
#include "linux_job.h"
#include "linux_proc.h"
#include "linux_signal.h"
#include "linux_tmpfs.h"
#include "memory.h"
#include "percpu.h"
#include "scheduler.h"
#include "smp.h"

#define ENOENT 2
#define ESRCH 3
#define ENOMEM 12
#define EINVAL 22

extern int64_t maios_realtime_offset(void);

/* ---- Nós -------------------------------------------------------------------- */

enum {
    NONE,
    /* diretórios */
    ROOT, PROCESS, THREADS, THREAD, DESCRIPTORS, SYS, SYS_KERNEL, SYS_RANDOM, TTY,
    SYSFS, SYSFS_DEVICES, SYSFS_SYSTEM, SYSFS_CPUS, SYSFS_CPU,
    /* links */
    SELF, THREAD_SELF, MOUNTS_LINK, EXE, CWD, ROOT_LINK, DESCRIPTOR,
    /* arquivos */
    STAT, MEMINFO, UPTIME, LOADAVG, CPUINFO, VERSION, FILESYSTEMS, SWAPS, VMSTAT, CMDLINE,
    TTY_DRIVERS, OSTYPE, OSRELEASE, KERNEL_VERSION, HOSTNAME, PID_MAX, THREADS_MAX, CAP_LAST_CAP,
    BOOT_ID, UUID,
    P_STAT, P_STATUS, P_STATM, P_CMDLINE, P_COMM, P_MAPS, P_MOUNTS, P_MOUNTINFO,
    CPU_LIST
};

/* kind | processo | thread, descritor ou CPU (até 1023). */
static uint32_t make_node(unsigned int kind, uint32_t pid, uint32_t sub) { return kind << 20 | pid << 11 | sub; }
static unsigned int node_kind(uint32_t node) { return node >> 20; }
static uint32_t node_pid(uint32_t node) { return node >> 11 & 0x1ffu; }
static uint32_t node_sub(uint32_t node) { return node & 0x7ffu; }
_Static_assert(MAIOS_TASK_LIMIT < 0x200u && LINUX_FD_NUMBERS <= 0x800u, "campos do nó");

/* Nomes fixos. Uma thread tem os mesmos arquivos do processo, menos task. */
static const struct { uint8_t parent, kind; const char *name; } entries[] = {
    { ROOT, SELF, "self" }, { ROOT, THREAD_SELF, "thread-self" }, { ROOT, STAT, "stat" },
    { ROOT, MEMINFO, "meminfo" }, { ROOT, UPTIME, "uptime" }, { ROOT, LOADAVG, "loadavg" },
    { ROOT, CPUINFO, "cpuinfo" }, { ROOT, VERSION, "version" }, { ROOT, MOUNTS_LINK, "mounts" },
    { ROOT, FILESYSTEMS, "filesystems" }, { ROOT, SWAPS, "swaps" }, { ROOT, VMSTAT, "vmstat" },
    { ROOT, CMDLINE, "cmdline" }, { ROOT, SYS, "sys" }, { ROOT, TTY, "tty" },
    { TTY, TTY_DRIVERS, "drivers" }, { SYS, SYS_KERNEL, "kernel" },
    { SYS_KERNEL, OSTYPE, "ostype" }, { SYS_KERNEL, OSRELEASE, "osrelease" },
    { SYS_KERNEL, KERNEL_VERSION, "version" }, { SYS_KERNEL, HOSTNAME, "hostname" },
    { SYS_KERNEL, PID_MAX, "pid_max" }, { SYS_KERNEL, THREADS_MAX, "threads-max" },
    { SYS_KERNEL, CAP_LAST_CAP, "cap_last_cap" }, { SYS_KERNEL, SYS_RANDOM, "random" },
    { SYS_RANDOM, BOOT_ID, "boot_id" }, { SYS_RANDOM, UUID, "uuid" },
    { PROCESS, P_STAT, "stat" }, { PROCESS, P_STATUS, "status" }, { PROCESS, P_STATM, "statm" },
    { PROCESS, P_CMDLINE, "cmdline" }, { PROCESS, P_COMM, "comm" }, { PROCESS, P_MAPS, "maps" },
    { PROCESS, P_MOUNTS, "mounts" }, { PROCESS, P_MOUNTINFO, "mountinfo" }, { PROCESS, EXE, "exe" },
    { PROCESS, CWD, "cwd" }, { PROCESS, ROOT_LINK, "root" }, { PROCESS, DESCRIPTORS, "fd" },
    { PROCESS, THREADS, "task" },
    { SYSFS, SYSFS_DEVICES, "devices" }, { SYSFS_DEVICES, SYSFS_SYSTEM, "system" },
    { SYSFS_SYSTEM, SYSFS_CPUS, "cpu" }, { SYSFS_CPUS, CPU_LIST, "online" },
    { SYSFS_CPUS, CPU_LIST, "possible" }, { SYSFS_CPUS, CPU_LIST, "present" }
};
#define ENTRY_COUNT (sizeof(entries) / sizeof(entries[0]))

static int entry_in(size_t index, unsigned int directory)
{
    if (directory == THREAD) return entries[index].parent == PROCESS && entries[index].kind != THREADS;
    return entries[index].parent == directory;
}

static size_t decimal(uint64_t value, char text[21])
{
    char digits[20];
    size_t count = 0, length = 0;
    do { digits[count++] = (char)('0' + value % 10u); value /= 10u; } while (value);
    while (count) text[length++] = digits[--count];
    text[length] = 0;
    return length;
}

/* Número sem zeros à esquerda, ou -1. */
static int parse_number(const char *text, uint32_t limit)
{
    uint32_t value = 0;
    if (!*text || (*text == '0' && text[1])) return -1;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') return -1;
        value = value * 10u + (uint32_t)(*text - '0');
        if (value > limit) return -1;
    }
    return (int)value;
}

static unsigned int process_group(uint32_t pid)
{
    linux_process_info_t info;
    if (!linux_process_info(pid, &info) || info.exited) return MAIOS_TASK_LIMIT;
    return task_linux_files_group(info.task);
}

static int exists(uint32_t node)
{
    uint32_t pid = node_pid(node), sub = node_sub(node);
    unsigned int kind = node_kind(node);
    if (!pid) return kind != NONE;
    if (!linux_process_exists(pid)) return 0;
    if (kind == DESCRIPTOR) {
        char text[8];
        return linux_fd_describe(process_group(pid), sub, text, sizeof(text));
    }
    return !sub || linux_thread_task(pid, sub) < MAIOS_TASK_LIMIT;
}

uint32_t linux_proc_mount(const char *path)
{
    return !strcmp(path, "/proc") ? make_node(ROOT, 0, 0) : !strcmp(path, "/sys") ? make_node(SYSFS, 0, 0) : 0;
}

int linux_proc_is_sysfs(uint32_t node)
{
    unsigned int kind = node_kind(node);
    return (kind >= SYSFS && kind <= SYSFS_CPU) || kind == CPU_LIST;
}

uint32_t linux_proc_lookup(uint32_t directory, const char *name)
{
    unsigned int kind = node_kind(directory);
    uint32_t pid = node_pid(directory), node = 0;
    int number;
    if (!exists(directory)) return 0;
    for (size_t i = 0; i < ENTRY_COUNT; ++i)
        if (entry_in(i, kind) && !strcmp(entries[i].name, name))
            return make_node(entries[i].kind, pid, kind == THREAD && entries[i].kind != DESCRIPTORS ? node_sub(directory) : 0);
    if (kind == ROOT && (number = parse_number(name, MAIOS_TASK_LIMIT)) > 0) node = make_node(PROCESS, (uint32_t)number, 0);
    if (kind == THREADS && (number = parse_number(name, MAIOS_TASK_LIMIT)) > 0)
        node = make_node(THREAD, pid, (uint32_t)number);
    if (kind == DESCRIPTORS && (number = parse_number(name, LINUX_FD_NUMBERS - 1u)) >= 0)
        node = make_node(DESCRIPTOR, pid, (uint32_t)number);
    if (kind == SYSFS_CPUS && !strncmp(name, "cpu", 3) && (number = parse_number(name + 3, MAIOS_MAX_CPUS)) >= 0 &&
        smp_cpu_online((unsigned int)number)) node = make_node(SYSFS_CPU, 0, (uint32_t)number);
    return node && exists(node) ? node : 0;
}

int linux_proc_child(uint32_t directory, uint32_t *position, char name[32], uint32_t *node)
{
    unsigned int kind = node_kind(directory);
    uint32_t pid = node_pid(directory);
    if (!exists(directory)) return 0;
    if (*position < 2u) {
        strcpy(name, *position ? ".." : ".");
        *node = directory;
        ++*position;
        return 1;
    }
    for (; *position < 2u + ENTRY_COUNT; ++*position) {
        size_t i = *position - 2u;
        if (!entry_in(i, kind)) continue;
        strcpy(name, entries[i].name);
        *node = make_node(entries[i].kind, pid, kind == THREAD && entries[i].kind != DESCRIPTORS ? node_sub(directory) : 0);
        ++*position;
        return 1;
    }
    /* Depois dos fixos, os numerados: a posição continua valendo se algum some. */
    uint32_t limit = kind == ROOT || kind == THREADS ? MAIOS_TASK_LIMIT + 1u : kind == DESCRIPTORS ? LINUX_FD_NUMBERS :
                     kind == SYSFS_CPUS ? MAIOS_MAX_CPUS : 0;
    unsigned int group = kind == DESCRIPTORS ? process_group(pid) : 0;
    for (uint32_t number = *position - 2u - (uint32_t)ENTRY_COUNT; number < limit; ++number) {
        uint32_t found = 0;
        char text[8];
        if (kind == ROOT && number && linux_process_exists(number)) found = make_node(PROCESS, number, 0);
        else if (kind == THREADS && number) {
            uint32_t tid = linux_thread_id(pid, number - 1u);
            if (tid) found = make_node(THREAD, pid, tid);
        } else if (kind == DESCRIPTORS && linux_fd_describe(group, number, text, sizeof(text)))
            found = make_node(DESCRIPTOR, pid, number);
        else if (kind == SYSFS_CPUS && smp_cpu_online(number)) found = make_node(SYSFS_CPU, 0, number);
        if (!found) continue;
        size_t prefix = kind == SYSFS_CPUS ? 3u : 0u;
        memcpy(name, "cpu", prefix);
        (void)decimal(kind == THREADS ? node_sub(found) : number, name + prefix);
        *node = found;
        *position = number + 3u + (uint32_t)ENTRY_COUNT;
        return 1;
    }
    return 0;
}

int linux_proc_info(uint32_t node, linux_proc_info_t *info)
{
    unsigned int kind = node_kind(node);
    if (!exists(node)) return 0;
    *info = (linux_proc_info_t){ .mode = 0100444, .links = 1 };
    if (kind < SELF) *info = (linux_proc_info_t){ .mode = 0040555, .links = 2 };
    else if (kind < STAT) info->mode = 0120777;
    else if (kind == P_COMM) info->mode = 0100644;
    return 1;
}

/* ---- Nomes, argumentos e início de cada tarefa -------------------------------- */

#define ARGUMENTS_MAX 4096u
static char task_names[MAIOS_TASK_LIMIT][LINUX_TASK_NAME];
static uint64_t task_started[MAIOS_TASK_LIMIT];
static char process_arguments[MAIOS_TASK_LIMIT][ARGUMENTS_MAX]; /* índice pid - 1 */
static uint16_t process_arguments_length[MAIOS_TASK_LIMIT];
static uint64_t processes_created;

void linux_proc_reset(unsigned int root_task)
{
    memset(task_names, 0, sizeof(task_names));
    memset(process_arguments_length, 0, sizeof(process_arguments_length));
    if (root_task < MAIOS_TASK_LIMIT) task_started[root_task] = scheduler_ticks();
}

void linux_proc_task_started(unsigned int parent, unsigned int child, int process)
{
    ++processes_created; /* o Linux também conta as threads */
    memcpy(task_names[child], task_names[parent], LINUX_TASK_NAME);
    task_started[child] = scheduler_ticks();
    task_cpu_ticks[child] = 0;
    uint32_t pid = linux_task_pid(parent);
    if (!process || !pid) return;
    process_arguments_length[child] = process_arguments_length[pid - 1u];
    memcpy(process_arguments[child], process_arguments[pid - 1u], process_arguments_length[child]);
}

const char *linux_proc_task_name(unsigned int task) { return task < MAIOS_TASK_LIMIT ? task_names[task] : ""; }

void linux_proc_set_task_name(unsigned int task, const char *name)
{
    if (task >= MAIOS_TASK_LIMIT) return;
    size_t length = strlen(name);
    if (length >= LINUX_TASK_NAME) length = LINUX_TASK_NAME - 1u;
    memset(task_names[task], 0, LINUX_TASK_NAME);
    memcpy(task_names[task], name, length);
}

void linux_proc_exec(unsigned int task, const char *path, const char *const *arguments, size_t count)
{
    uint32_t pid = linux_task_pid(task);
    if (!pid) return;
    const char *name = path;
    for (const char *p = path; *p; ++p) if (*p == '/') name = p + 1;
    linux_proc_set_task_name(task, name);
    size_t used = 0;
    for (size_t i = 0; i < count && used < ARGUMENTS_MAX; ++i)
        for (const char *p = arguments[i]; used < ARGUMENTS_MAX; ++p) {
            process_arguments[pid - 1u][used++] = *p;
            if (!*p) break;
        }
    process_arguments_length[pid - 1u] = (uint16_t)used;
}

/* ---- Carga média --------------------------------------------------------------- */

static uint32_t load_average[3];

static int task_running(unsigned int task)
{
    uint32_t pid = linux_task_pid(task);
    return pid && task_run_state(task) == 'R' && !linux_signal_stopped(pid);
}

static unsigned int running_tasks(void)
{
    unsigned int count = 0;
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task) count += task_running(task) != 0;
    return count;
}

/* Como no Linux: média exponencial, com uma amostra a cada 5 s. */
void linux_proc_tick(uint64_t now)
{
    static uint64_t next;
    static const uint32_t decay[3] = { 1884, 2014, 2037 };
    const uint32_t one = 1u << LINUX_LOAD_SHIFT;
    if (now < next) return;
    next = now + 5u * SCHEDULER_HZ;
    uint64_t active = (uint64_t)running_tasks() * one;
    for (unsigned int i = 0; i < 3; ++i) {
        uint64_t load = load_average[i] * (uint64_t)decay[i] + active * (one - decay[i]);
        if (active >= load_average[i]) load += one - 1u;
        load_average[i] = (uint32_t)(load / one);
    }
}

void linux_proc_load(uint32_t load[3]) { memcpy(load, load_average, sizeof(load_average)); }

/* ---- Escrita do texto ------------------------------------------------------------ */

typedef struct {
    linux_proc_sink_t sink;
    void *context;
    size_t used;
    int failed;
    char buffer[256];
} output_t;

static void flush(output_t *out)
{
    if (out->used && !out->failed && !out->sink(out->context, out->buffer, out->used)) out->failed = 1;
    out->used = 0;
}

static void bytes(output_t *out, const char *data, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        if (out->used == sizeof(out->buffer)) flush(out);
        out->buffer[out->used++] = data[i];
    }
}

static void text(output_t *out, const char *value) { bytes(out, value, strlen(value)); }

static void number(output_t *out, uint64_t value)
{
    char digits[21];
    bytes(out, digits, decimal(value, digits));
}

static void padded(output_t *out, uint64_t value, size_t width)
{
    char digits[21];
    size_t length = decimal(value, digits);
    while (length < width--) text(out, " ");
    bytes(out, digits, length);
}

static void hundredths(output_t *out, uint64_t value)
{
    number(out, value / 100u);
    text(out, value % 100u < 10u ? ".0" : ".");
    number(out, value % 100u);
}

static void hex(output_t *out, uint64_t value, unsigned int digits)
{
    while (digits--) bytes(out, &"0123456789abcdef"[value >> (digits * 4u) & 15u], 1);
}

/* "Nome:      123 kB" */
static void kilobytes(output_t *out, const char *name, uint64_t value)
{
    text(out, name);
    padded(out, value, 24u - strlen(name));
    text(out, " kB\n");
}

/* ---- Arquivos do sistema ----------------------------------------------------------- */

static void cpu_line(output_t *out, uint64_t busy, uint64_t idle)
{
    /* user nice system idle iowait irq softirq steal guest guest_nice. O tick não
     * separa kernel de usuário: tudo conta como usuário. */
    text(out, " ");
    number(out, busy);
    text(out, " 0 0 ");
    number(out, idle);
    text(out, " 0 0 0 0 0 0\n");
}

static void cpu_totals(uint64_t *busy, uint64_t *idle, uint64_t *switches)
{
    *busy = *idle = *switches = 0;
    for (unsigned int i = 0; i < MAIOS_MAX_CPUS; ++i) {
        if (!smp_cpu_online(i)) continue;
        *busy += cpu_local(i)->busy_ticks;
        *idle += cpu_local(i)->idle_ticks;
        *switches += cpu_local(i)->context_switches;
    }
}

static void system_stat(output_t *out)
{
    uint64_t busy, idle, switches;
    cpu_totals(&busy, &idle, &switches);
    text(out, "cpu ");
    cpu_line(out, busy, idle);
    for (unsigned int i = 0; i < MAIOS_MAX_CPUS; ++i) {
        if (!smp_cpu_online(i)) continue;
        text(out, "cpu");
        number(out, i);
        cpu_line(out, cpu_local(i)->busy_ticks, cpu_local(i)->idle_ticks);
    }
    text(out, "intr 0\nctxt ");
    number(out, switches);
    text(out, "\nbtime ");
    number(out, (uint64_t)maios_realtime_offset());
    text(out, "\nprocesses ");
    number(out, processes_created);
    text(out, "\nprocs_running ");
    number(out, running_tasks());
    text(out, "\nprocs_blocked 0\n");
}

static uint64_t tmpfs_pages(void)
{
    uint64_t pages, free_pages, nodes, free_nodes;
    tmpfs_space(&pages, &free_pages, &nodes, &free_nodes);
    return pages - free_pages;
}

static void meminfo(output_t *out)
{
    uint64_t available = memory_free_bytes() / 1024u, shared = tmpfs_pages() * 4u;
    kilobytes(out, "MemTotal:", memory_usable_bytes() / 1024u);
    kilobytes(out, "MemFree:", available);
    /* O cache de arquivos não encolhe quando falta memória: só o que está livre
     * pode ser usado. */
    kilobytes(out, "MemAvailable:", available);
    kilobytes(out, "Buffers:", 0);
    kilobytes(out, "Cached:", linux_fs_cached_pages() * 4u + shared);
    kilobytes(out, "SwapCached:", 0);
    kilobytes(out, "SwapTotal:", 0);
    kilobytes(out, "SwapFree:", 0);
    kilobytes(out, "Dirty:", 0);
    kilobytes(out, "Writeback:", 0);
    kilobytes(out, "Shmem:", shared);
    kilobytes(out, "SReclaimable:", 0);
}

static void uptime(output_t *out)
{
    uint64_t busy, idle, switches;
    cpu_totals(&busy, &idle, &switches);
    hundredths(out, scheduler_time_ns() / 10000000u);
    text(out, " ");
    hundredths(out, idle * 100u / SCHEDULER_HZ);
    text(out, "\n");
}

static void loadavg(output_t *out)
{
    unsigned int total = 0, last = 1;
    uint64_t newest = 0;
    for (unsigned int task = 0; task < MAIOS_TASK_LIMIT; ++task) {
        uint32_t pid = linux_task_pid(task);
        if (!pid) continue;
        ++total;
        if (task_started[task] >= newest) { newest = task_started[task]; last = linux_thread_id(pid, task); }
    }
    for (unsigned int i = 0; i < 3; ++i) {
        /* Arredonda para centésimos, como o Linux (+ 1/200). */
        hundredths(out, ((uint64_t)load_average[i] * 100u + (1u << (LINUX_LOAD_SHIFT - 1u))) >> LINUX_LOAD_SHIFT);
        text(out, " ");
    }
    number(out, running_tasks());
    text(out, "/");
    number(out, total);
    text(out, " ");
    number(out, last);
    text(out, "\n");
}

static void cpuid(uint32_t leaf, uint32_t registers[4])
{
    __asm__ volatile("cpuid" : "=a"(registers[0]), "=b"(registers[1]), "=c"(registers[2]), "=d"(registers[3])
                             : "a"(leaf), "c"(0));
}

static void cpuinfo(output_t *out)
{
    /* Só o que os programas podem usar: o kernel guarda o estado com fxsave, que
     * não cobre o AVX. */
    static const struct { uint8_t reg, bit; const char *name; } flags[] = {
        { 3, 0, "fpu" }, { 3, 4, "tsc" }, { 3, 5, "msr" }, { 3, 6, "pae" }, { 3, 8, "cx8" }, { 3, 9, "apic" },
        { 3, 15, "cmov" }, { 3, 19, "clflush" }, { 3, 23, "mmx" }, { 3, 24, "fxsr" }, { 3, 25, "sse" },
        { 3, 26, "sse2" }, { 3, 28, "ht" }, { 2, 0, "pni" }, { 2, 1, "pclmulqdq" }, { 2, 9, "ssse3" },
        { 2, 13, "cx16" }, { 2, 19, "sse4_1" }, { 2, 20, "sse4_2" }, { 2, 23, "popcnt" }, { 2, 25, "aes" },
        { 2, 30, "rdrand" }, { 2, 31, "hypervisor" }
    };
    uint32_t base[4], features[4], extended[4];
    char vendor[13] = {0}, model[49] = {0};
    cpuid(0, base);
    memcpy(vendor, &base[1], 4);
    memcpy(vendor + 4, &base[3], 4);
    memcpy(vendor + 8, &base[2], 4);
    cpuid(1, features);
    cpuid(0x80000000u, extended);
    if (extended[0] >= 0x80000004u)
        for (uint32_t i = 0; i < 3; ++i) { cpuid(0x80000002u + i, extended); memcpy(model + 16u * i, extended, 16); }
    uint32_t family = features[0] >> 8 & 15u, number_of_model = features[0] >> 4 & 15u;
    if (family == 6u || family == 15u) number_of_model |= (features[0] >> 16 & 15u) << 4;
    if (family == 15u) family += features[0] >> 20 & 255u;
    uint64_t khz = scheduler_tsc_hz() / 1000u;
    for (unsigned int i = 0; i < MAIOS_MAX_CPUS; ++i) {
        if (!smp_cpu_online(i)) continue;
        text(out, "processor\t: ");
        number(out, i);
        text(out, "\nvendor_id\t: ");
        text(out, vendor);
        text(out, "\ncpu family\t: ");
        number(out, family);
        text(out, "\nmodel\t\t: ");
        number(out, number_of_model);
        text(out, "\nmodel name\t: ");
        text(out, model);
        text(out, "\nstepping\t: ");
        number(out, features[0] & 15u);
        text(out, "\ncpu MHz\t\t: ");
        number(out, khz / 1000u);
        text(out, khz % 1000u < 10u ? ".00" : khz % 1000u < 100u ? ".0" : ".");
        number(out, khz % 1000u);
        text(out, "\nphysical id\t: 0\nsiblings\t: ");
        number(out, smp_online_count());
        text(out, "\ncore id\t\t: ");
        number(out, i);
        text(out, "\ncpu cores\t: ");
        number(out, smp_online_count());
        text(out, "\napicid\t\t: ");
        number(out, smp_cpu_apic_id(i));
        text(out, "\nfpu\t\t: yes\nflags\t\t:");
        for (size_t f = 0; f < sizeof(flags) / sizeof(flags[0]); ++f)
            if (features[flags[f].reg] >> flags[f].bit & 1u) { text(out, " "); text(out, flags[f].name); }
        text(out, " lm\n\n");
    }
}

static void vmstat(output_t *out)
{
    text(out, "nr_free_pages ");
    number(out, memory_free_bytes() / 4096u);
    text(out, "\nnr_file_pages ");
    number(out, linux_fs_cached_pages() + tmpfs_pages());
    text(out, "\nnr_shmem ");
    number(out, tmpfs_pages());
    text(out, "\npgpgin 0\npgpgout 0\npswpin 0\npswpout 0\n");
}

/* Um UUID da versão 4. */
static void uuid(output_t *out, int boot)
{
    static uint8_t boot_id[16];
    uint8_t value[16];
    static uint8_t ready;
    if (!boot || !ready) linux_random_bytes(value, sizeof(value));
    if (boot) {
        if (!ready) memcpy(boot_id, value, sizeof(value));
        ready = 1;
        memcpy(value, boot_id, sizeof(value));
    }
    value[6] = (uint8_t)((value[6] & 0x0fu) | 0x40u);
    value[8] = (uint8_t)((value[8] & 0x3fu) | 0x80u);
    for (unsigned int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) text(out, "-");
        hex(out, value[i], 2);
    }
    text(out, "\n");
}

static void cpu_list(output_t *out)
{
    text(out, "0");
    if (smp_online_count() > 1u) { text(out, "-"); number(out, smp_online_count() - 1u); }
    text(out, "\n");
}

static void mounts(output_t *out, int mountinfo)
{
    static const struct { const char *source, *target, *type, *options, *device; } table[] = {
        { "/dev/vda", "/", "ext4", "rw,relatime", "0:1" },
        { "proc", "/proc", "proc", "rw,relatime", "0:4" },
        { "sysfs", "/sys", "sysfs", "ro,relatime", "0:5" },
        { "tmpfs", "/tmp", "tmpfs", "rw,relatime", "0:2" }
    };
    for (unsigned int i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (mountinfo) { /* id pai dispositivo raiz destino opções - tipo origem opções */
            number(out, 20u + i);
            text(out, i ? " 20 " : " 1 ");
            text(out, table[i].device);
            text(out, " / ");
            text(out, table[i].target);
            text(out, " ");
            text(out, table[i].options);
            text(out, " - ");
            text(out, table[i].type);
            text(out, " ");
            text(out, table[i].source);
            text(out, " rw\n");
            continue;
        }
        text(out, table[i].source);
        text(out, " ");
        text(out, table[i].target);
        text(out, " ");
        text(out, table[i].type);
        text(out, " ");
        text(out, table[i].options);
        text(out, " 0 0\n");
    }
}

/* ---- Arquivos dos processos ------------------------------------------------------------ */

typedef struct { uint64_t pages, present; } usage_t;

static usage_t memory_usage(const linux_process_info_t *info)
{
    usage_t usage = {0};
    memory_region_t region = {0};
    uint64_t space = info->exited ? 0 : task_address_space(info->task);
    while (space && memory_next_region(space, region.end, &region)) {
        usage.pages += (region.end - region.start) / 4096u;
        usage.present += region.present_pages;
    }
    return usage;
}

static void maps(output_t *out, const linux_process_info_t *info)
{
    memory_region_t region = {0};
    uint64_t space = info->exited ? 0 : task_address_space(info->task);
    while (space && !out->failed && memory_next_region(space, region.end, &region)) {
        hex(out, region.start, 16);
        text(out, "-");
        hex(out, region.end, 16);
        /* Sem NX nas tabelas de páginas: o que se lê também se executa. A área
         * gravável aparece sem x, que é como os programas a pedem. */
        text(out, !region.readable ? " ---" : region.writable ? " rw-" : " r-x");
        text(out, region.shared ? "s" : "p");
        text(out, " 00000000 00:00 0");
        if (region.start < LINUX_ELF_STACK_TOP && region.end >= LINUX_ELF_STACK_TOP) text(out, " [stack]");
        text(out, "\n");
    }
}

static char state_letter(uint32_t pid, const linux_process_info_t *info, unsigned int task)
{
    return info->exited ? 'Z' : linux_signal_stopped(pid) ? 'T' : task_run_state(task);
}

static void process_stat(output_t *out, uint32_t pid, uint32_t tid, const linux_process_info_t *info, unsigned int task)
{
    uint32_t session = (uint32_t)linux_getsid(pid), ticks = tid ? task_cpu_ticks[task] : info->cpu_ticks;
    const linux_tty_t *tty = session && session == linux_console_tty.session ? &linux_console_tty :
                             session && session == linux_pty_tty.session ? &linux_pty_tty : 0;
    usage_t usage = memory_usage(info);
    uint64_t masks[5];
    linux_signal_masks(pid, task, masks);
    char state[2] = { state_letter(pid, info, task), 0 };
    number(out, tid ? tid : pid);
    text(out, " (");
    text(out, task_names[task]);
    text(out, ") ");
    text(out, state);
    text(out, " ");
    number(out, info->parent);
    text(out, " ");
    number(out, linux_job_group(pid));
    text(out, " ");
    number(out, session);
    text(out, " ");
    number(out, !tty ? 0 : tty == &linux_console_tty ? LINUX_CONSOLE_DEVICE : LINUX_PTY_DEVICE);
    text(out, " ");
    if (tty) number(out, tty->foreground);
    else text(out, "-1");
    const uint64_t fields[] = { /* do 9 (flags) ao 52 (exit_code), ver proc(5) */
        0, 0, 0, 0, 0, ticks, 0, tid ? 0 : info->children_ticks, 0, 20, 0, info->threads, 0,
        task_started[task], usage.pages * 4096u, usage.present, UINT64_MAX, 0, 0, 0, 0, 0,
        (masks[0] | masks[1]) & 0x7fffffffu, masks[2] & 0x7fffffffu, masks[3] & 0x7fffffffu, masks[4] & 0x7fffffffu,
        0, 0, 0, LINUX_SIGCHLD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, info->exit_status };
    _Static_assert(sizeof(fields) / sizeof(fields[0]) == 44, "campos 9 a 52");
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) { text(out, " "); number(out, fields[i]); }
    text(out, "\n");
}

static void process_status(output_t *out, uint32_t pid, uint32_t tid, const linux_process_info_t *info,
                           unsigned int task)
{
    static const char *const names[5] = { "SigPnd:\t", "ShdPnd:\t", "SigBlk:\t", "SigIgn:\t", "SigCgt:\t" };
    char state = state_letter(pid, info, task);
    uint64_t masks[5];
    linux_signal_masks(pid, task, masks);
    text(out, "Name:\t");
    text(out, task_names[task]);
    text(out, state == 'Z' ? "\nState:\tZ (zombie)" : state == 'T' ? "\nState:\tT (stopped)" :
              state == 'R' ? "\nState:\tR (running)" : "\nState:\tS (sleeping)");
    text(out, "\nTgid:\t");
    number(out, pid);
    text(out, "\nNgid:\t0\nPid:\t");
    number(out, tid ? tid : pid);
    text(out, "\nPPid:\t");
    number(out, info->parent);
    text(out, "\nTracerPid:\t0\nUid:\t0\t0\t0\t0\nGid:\t0\t0\t0\t0\nGroups:\t\n");
    if (!info->exited) {
        usage_t usage = memory_usage(info);
        kilobytes(out, "VmSize:\t", usage.pages * 4u);
        kilobytes(out, "VmRSS:\t", usage.present * 4u);
        kilobytes(out, "VmSwap:\t", 0);
    }
    text(out, "Threads:\t");
    number(out, info->threads);
    text(out, "\n");
    for (unsigned int i = 0; i < 5; ++i) {
        text(out, names[i]);
        hex(out, masks[i], 16);
        text(out, "\n");
    }
    static const char *const sets[5] = { "CapInh:\t", "CapPrm:\t", "CapEff:\t", "CapBnd:\t", "CapAmb:\t" };
    for (unsigned int i = 0; i < 5; ++i) {
        text(out, sets[i]);
        hex(out, i >= 1 && i <= 3 ? LINUX_ALL_CAPABILITIES : 0, 16);
        text(out, "\n");
    }
}

static int process_file(output_t *out, uint32_t node)
{
    uint32_t pid = node_pid(node), tid = node_sub(node);
    linux_process_info_t info;
    if (!linux_process_info(pid, &info)) return -ESRCH;
    unsigned int task = tid ? linux_thread_task(pid, tid) : info.task;
    if (task >= MAIOS_TASK_LIMIT) return -ESRCH;
    switch (node_kind(node)) {
    case P_STAT: process_stat(out, pid, tid, &info, task); break;
    case P_STATUS: process_status(out, pid, tid, &info, task); break;
    case P_STATM: {
        usage_t usage = memory_usage(&info);
        number(out, usage.pages);
        text(out, " ");
        number(out, usage.present);
        text(out, " 0 0 0 0 0\n");
        break;
    }
    case P_CMDLINE:
        if (!info.exited) bytes(out, process_arguments[pid - 1u], process_arguments_length[pid - 1u]);
        break;
    case P_COMM: text(out, task_names[task]); text(out, "\n"); break;
    case P_MAPS: maps(out, &info); break;
    case P_MOUNTS: mounts(out, 0); break;
    case P_MOUNTINFO: mounts(out, 1); break;
    default: return -EINVAL;
    }
    return 0;
}

int linux_proc_generate(uint32_t node, linux_proc_sink_t sink, void *context)
{
    output_t out = { .sink = sink, .context = context };
    int error = 0;
    if (node_pid(node)) error = process_file(&out, node);
    else switch (node_kind(node)) {
    case STAT: system_stat(&out); break;
    case MEMINFO: meminfo(&out); break;
    case UPTIME: uptime(&out); break;
    case LOADAVG: loadavg(&out); break;
    case CPUINFO: cpuinfo(&out); break;
    case VERSION: text(&out, "Linux version " LINUX_RELEASE " " LINUX_VERSION "\n"); break;
    case FILESYSTEMS: text(&out, "nodev\tproc\nnodev\tsysfs\nnodev\ttmpfs\n\text4\n"); break;
    case SWAPS: text(&out, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n"); break;
    case VMSTAT: vmstat(&out); break;
    case CMDLINE: text(&out, "maios\n"); break;
    case TTY_DRIVERS:
        text(&out, "/dev/console         /dev/console    5       1 system:console\n"
                   "/dev/ptmx            /dev/ptmx       5       2 system\n"
                   "pty_slave            /dev/pts      136 0-255 pty:slave\n");
        break;
    case OSTYPE: text(&out, "Linux\n"); break;
    case OSRELEASE: text(&out, LINUX_RELEASE "\n"); break;
    case KERNEL_VERSION: text(&out, LINUX_VERSION "\n"); break;
    case HOSTNAME: text(&out, LINUX_HOSTNAME "\n"); break;
    case PID_MAX: number(&out, MAIOS_TASK_LIMIT + 1u); text(&out, "\n"); break;
    case THREADS_MAX: number(&out, MAIOS_TASK_LIMIT); text(&out, "\n"); break;
    case CAP_LAST_CAP: text(&out, "40\n"); break;
    case BOOT_ID: uuid(&out, 1); break;
    case UUID: uuid(&out, 0); break;
    case CPU_LIST: cpu_list(&out); break;
    default: return -EINVAL;
    }
    if (error) return error;
    flush(&out);
    return out.failed ? -ENOMEM : 0;
}

int64_t linux_proc_readlink(uint32_t node, char *target, size_t capacity)
{
    unsigned int kind = node_kind(node), task = task_current_id();
    uint32_t pid = node_pid(node), self = linux_task_pid(task);
    if (!exists(node) || capacity < 32u) return -ENOENT;
    if (kind == MOUNTS_LINK) strcpy(target, "self/mounts");
    else if (kind == ROOT_LINK) strcpy(target, "/");
    else if (kind == SELF || kind == THREAD_SELF) {
        if (!self) return -ENOENT;
        size_t length = decimal(self, target);
        if (kind == THREAD_SELF) {
            strcpy(target + length, "/task/");
            (void)decimal(linux_thread_id(self, task), target + length + 6u);
        }
    } else if (kind == EXE || kind == CWD) {
        if (!linux_fs_group_path(process_group(pid), kind == EXE, target, capacity)) return -ENOENT;
    } else if (kind != DESCRIPTOR || !linux_fd_describe(process_group(pid), node_sub(node), target, capacity))
        return -EINVAL;
    return (int64_t)strlen(target);
}

/* Só o nome da thread pode ser trocado: é como o pthread_setname_np age nas outras. */
int64_t linux_proc_write(uint32_t node, const char *value, size_t length)
{
    linux_process_info_t info;
    uint32_t pid = node_pid(node);
    if (node_kind(node) != P_COMM) return -EINVAL;
    if (!linux_process_info(pid, &info)) return -ESRCH;
    unsigned int task = node_sub(node) ? linux_thread_task(pid, node_sub(node)) : info.task;
    if (task >= MAIOS_TASK_LIMIT) return -ESRCH;
    char name[LINUX_TASK_NAME] = {0};
    for (size_t i = 0; i < length && i + 1u < sizeof(name) && value[i] && value[i] != '\n'; ++i) name[i] = value[i];
    linux_proc_set_task_name(task, name);
    return (int64_t)length;
}
