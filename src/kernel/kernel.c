/* Entrada do kernel: inicializa o hardware e alterna login, desktop e console. */
#include "apic.h"
#include "console.h"
#include "e1000.h"
#include "gui.h"
#include "io.h"
#include "linux_compat.h"
#include "memory.h"
#include "net.h"
#include "netthread.h"
#include "percpu.h"
#include "scheduler.h"
#include "smp.h"
#include "system.h"
#include "terminal_auth.h"
#include "virtio_blk.h"

int disk_ready;
int local_session_active;
int network_stack_ready;

/* Usable RAM from the multiboot memory map (type 1 entries), including the
 * part above the PCI hole at 3-4 GiB. Without a map, the upper-memory size or
 * a 256 MiB guess is used. Returns the number of ranges. */
static unsigned int boot_memory_ranges(uint32_t magic, uint32_t info_address,
                                       memory_range_t *ranges, unsigned int capacity)
{
    const uint64_t fallback_limit = 0x10000000ull;
    unsigned int count = 0;
    if (magic != 0x2BADB002u || !info_address) {
        ranges[0] = (memory_range_t){0x100000ull, fallback_limit};
        return 1;
    }

    volatile uint32_t *info = (volatile uint32_t *)(uintptr_t)info_address;
    uint32_t flags = info[0];
    if (flags & (1u << 6)) {
        uint32_t map_length = info[11];
        uint32_t map_address = info[12];
        uint32_t offset = 0;
        while (map_address && offset <= map_length && map_length - offset >= 24u &&
               count < capacity) {
            volatile uint8_t *entry = (volatile uint8_t *)(uintptr_t)(map_address + offset);
            uint32_t entry_size = *(volatile uint32_t *)(void *)entry;
            if (entry_size < 20u || entry_size > map_length - offset - 4u) break;
            uint64_t base = *(volatile uint64_t *)(void *)(entry + 4);
            uint64_t length = *(volatile uint64_t *)(void *)(entry + 12);
            uint32_t type = *(volatile uint32_t *)(void *)(entry + 20);
            if (type == 1u && length && length <= UINT64_MAX - base)
                ranges[count++] = (memory_range_t){base, base + length};
            offset += entry_size + 4u;
        }
        if (count) return count;
    }

    if (flags & 1u) {
        ranges[0] = (memory_range_t){0x100000ull, 0x100000ull + (uint64_t)info[2] * 1024u};
        return 1;
    }
    ranges[0] = (memory_range_t){0x100000ull, fallback_limit};
    return 1;
}

/* Timer do escalonador e CPUs acordadas pelo smp_init(). */
static uint64_t boot_tsc;

void print_cpu_summary(void)
{
    print("Escalonador de tarefas ativo (");
    if (timer_source() == TIMER_SOURCE_LAPIC) {
        print("LAPIC timer ");
        print_u32(SCHEDULER_HZ);
        print(" Hz, ");
        print_u32((uint32_t)(lapic_timer_frequency() / 1000u));
        print(" kHz");
    } else {
        print("PIT ");
        print_u32(SCHEDULER_HZ);
        print(" Hz");
    }
    print(").\nCPUs: ");
    print_u32(smp_online_count());
    print(" de ");
    print_u32(smp_cpu_count());
    print(" online (APIC IDs:");
    for (unsigned int i = 0; i < smp_cpu_count(); ++i) {
        put_char(' ');
        print_u32(smp_cpu_apic_id(i));
        if (!smp_cpu_online(i)) put_char('!');
    }
    print("); escalonador em todas as CPUs online.\n");
    uint64_t elapsed = __builtin_ia32_rdtsc() - boot_tsc;
    for (unsigned int i = 0; i < smp_cpu_count(); ++i) {
        const cpu_local_t *cpu = cpu_local(i);
        uint64_t total = cpu->busy_ticks + cpu->idle_ticks;
        print("  CPU ");
        print_u32(i);
        print(": ");
        print_u32(total ? (uint32_t)(cpu->busy_ticks * 100u / total) : 0);
        print("% ocupada, ");
        print_u32((uint32_t)cpu->context_switches);
        print(" trocas de tarefa, ");
        print_u32((uint32_t)cpu->ipis_received);
        print(" IPIs, ");
        print_u32(elapsed ? (uint32_t)(cpu->lock_wait_cycles * 100u / elapsed) : 0);
        print("% esperando o kernel lock\n");
    }
    uint64_t requests, bytes, cycles;
    virtio_blk_stats(&requests, &bytes, &cycles);
    print("  Disco: ");
    print_u32((uint32_t)requests);
    print(" pedidos, ");
    print_u32((uint32_t)(bytes >> 20));
    print(" MiB, ");
    print_u32(elapsed ? (uint32_t)(cycles * 100u / elapsed) : 0);
    print(virtio_blk_irq_enabled() ? "% do tempo com pedido no dispositivo (MSI-X)\n"
                                   : "% do tempo com pedido no dispositivo (polling)\n");
    uint64_t block_writes, flushes, room_flushes, write_requests;
    ext4_cache_stats(&block_writes, &flushes, &room_flushes, &write_requests);
    uint64_t net_interrupts, net_rounds;
    int net_irq;
    net_thread_stats(&net_interrupts, &net_rounds, &net_irq);
    print("  Rede: ");
    print_u32((uint32_t)net_rounds);
    print(" passadas da tarefa de rede, ");
    print_u32((uint32_t)net_interrupts);
    print(net_irq ? " interrupcoes (IOAPIC)\n" : " interrupcoes (sem IOAPIC: a cada tick)\n");
    uint64_t io_woken, io_timed_out;
    io_event_stats(&io_woken, &io_timed_out);
    print("  Esperas de E/S (poll, epoll, sockets, eventfd): ");
    print_u32((uint32_t)io_woken);
    print(" acordadas por evento, ");
    print_u32((uint32_t)io_timed_out);
    print(" pelo tick\n");
    print("  Cache ext4: ");
    print_u32((uint32_t)block_writes);
    print(" blocos escritos, ");
    print_u32((uint32_t)write_requests);
    print(" pedidos de escrita em ");
    print_u32((uint32_t)flushes);
    print(" gravacoes (");
    print_u32((uint32_t)room_flushes);
    print(" por falta de lugar)\n");
    ext4_journal_stats_t journal;
    ext4_journal_stats(&journal);
    if (!journal.state) print("  Journal ext4: o disco nao tem (make journal)\n");
    else {
        print("  Journal ext4: ");
        print_u32((uint32_t)journal.commits);
        print(" commits, ");
        print_u32((uint32_t)journal.blocks);
        print(journal.state > 0 ? " blocos de metadados\n"
                                : " blocos de metadados; PARADO por falha, disco so para leitura\n");
    }
}

static void journal_task(void *argument)
{
    (void)argument;
    volatile uint32_t never = 0;
    for (;;) {
        ext4_journal_service();
        linux_init_service();
        (void)task_block_on_if_u32_unchanged((uint64_t)(uintptr_t)&never, &never, 0,
                                             scheduler_ticks() + SCHEDULER_HZ / 5u);
    }
}

void kernel_main(uint32_t boot_magic_value, uint32_t boot_info_address)
{
    console_init();
    /* TSS da CPU 0 antes de tudo: é por ele que o kernel lock identifica a
     * CPU, e o lock já é usado no boot (virtio, DHCP). */
    extern uint8_t kernel_stack_top[];
    percpu_install(0, (uint64_t)(uintptr_t)kernel_stack_top);
    boot_tsc = __builtin_ia32_rdtsc();
    /* Keep console output on COM1 so it survives a VGA screen reset. */
    outb(0x3F9, 0x00);
    outb(0x3FB, 0x80);
    outb(0x3F8, 0x03);
    outb(0x3F9, 0x00);
    outb(0x3FB, 0x03);
    outb(0x3FA, 0xC7);
    outb(0x3FC, 0x0B);
    serial_console_ready = 1;
    if (boot_magic_value == 0x2BADB002u && boot_info_address) {
        volatile uint32_t *mbi = (volatile uint32_t *)(uintptr_t)boot_info_address;
        if (mbi[0] & (1u << 12)) {
            uint64_t address = *(volatile uint64_t *)(uintptr_t)(boot_info_address + 88);
            uint32_t pitch = *(volatile uint32_t *)(uintptr_t)(boot_info_address + 96);
            uint32_t width = *(volatile uint32_t *)(uintptr_t)(boot_info_address + 100);
            uint32_t height = *(volatile uint32_t *)(uintptr_t)(boot_info_address + 104);
            uint8_t bpp = *(volatile uint8_t *)(uintptr_t)(boot_info_address + 108);
            uint8_t type = *(volatile uint8_t *)(uintptr_t)(boot_info_address + 109);
            if (bpp == 32 && type == 1 && address < 0x100000000ull && width <= 4096 && height <= 2160 && pitch >= width * 4) {
                gui_fb = (uint32_t *)(uintptr_t)address; gui_pitch = pitch; gui_width = width; gui_height = height;
                console->cells = console->shadow; /* the text buffer is not visible in graphics mode */
            }
        }
    }
    clear_screen();
    memory_range_t memory_ranges[MAIOS_MEMORY_RANGE_LIMIT];
    unsigned int memory_range_count = boot_memory_ranges(
        boot_magic_value, boot_info_address, memory_ranges, MAIOS_MEMORY_RANGE_LIMIT);
    if (memory_init(memory_ranges, memory_range_count)) {
        print("Memoria x86_64 disponivel: ");
        print_u32((uint32_t)(memory_usable_bytes() >> 20));
        print(" MiB para paginas de usuario.\n");
    }
    else print("Memoria insuficiente para paginas de usuario.\n");
    disk_ready = ext4_mount();
    uint8_t mac[6];
    int network_device_ready = e1000_init(mac);
    network_stack_ready = network_device_ready;
    if (network_stack_ready) net_init(mac);
    print("maiOs 0.1 - terminal do sistema\nDigite 'help' para ver os comandos.\n\n");
    if (disk_ready) {
        print("Disco pronto.\n");
        ext4_journal_stats_t journal;
        ext4_journal_stats(&journal);
        if (journal.replayed) {
            print("Journal do ext4: ");
            print_u32(journal.replayed);
            print(" transacoes recuperadas.\n");
        }
    }
    else {
        print("Imagem ext4 ausente ou com recursos nao suportados.\n");
        if (virtio_blk_last_error()) {
            print("Diagnostico virtio-blk: ");
            print_u32((uint32_t)virtio_blk_last_error());
            put_char('\n');
        }
        if (ext4_mount_last_error()) {
            print("Diagnostico ext4: ");
            print_u32((uint32_t)ext4_mount_last_error());
            put_char('\n');
            if (ext4_mount_last_error() >= 8)
                print("Rode e2fsck -f na imagem, no Linux, com o maiOS desligado.\n");
        }
    }
    if (network_device_ready) {
        print("E1000 inicializada. MAC=");
        for (uint8_t i = 0; i < 6; ++i) {
            if (i) put_char(':');
            print_hex_byte(mac[i]);
        }
        put_char('\n');
        print("Solicitando configuracao DHCP...\n");
        if (net_dhcp_configure()) print("Configuracao recebida por DHCP.\n");
        else print("DHCP indisponivel; usando configuracao estatica 10.0.2.15/24.\n");
    } else {
        print("Placa E1000 nao encontrada ou falha na inicializacao.\n");
    }
    scheduler_init();
    smp_init(boot_magic_value, boot_info_address);
    if (network_stack_ready) net_thread_start();
    if (disk_ready) (void)task_create(journal_task, 0);
    initialize_realtime();
    print_cpu_summary();
    print("Preparando autenticacao...\n");
    if (gui_fb) {
        gui_fill_physical(0, 0, (int)gui_width, (int)gui_height, 0x00152136);
        gui_text(20, 30, "Preparando autenticacao...", 0x00ffffff, 2);
    }
    int authentication = disk_ready ? terminal_auth_prepare() : -1;
    if (authentication < 0) {
        const char *message = "Credenciais indisponiveis. Verifique o disco ext4 e o suporte a RDRAND.";
        print(message);
        print("\n");
        if (gui_fb) {
        gui_fill_physical(0, 0, (int)gui_width, (int)gui_height, 0x00152136);
            gui_text(20, 30, message, 0x00ffffff, 1);
        }
        for (;;) __asm__ volatile("hlt");
    }

    int setup = authentication == 0;
    for (;;) {
        if (gui_fb && gui_width >= 640 && gui_height >= 480) graphical_login(&setup);
        else text_login(&setup);
        if (gui_fb) win_desktop();
        if (local_session_active) run_local_console();
        if (disk_ready) (void)ext4_chdir("/");
        clear_screen();
    }
}
