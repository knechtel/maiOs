#include "virtio_blk.h"
#include "scheduler.h"
#include "apic.h"
#include "fslock.h"
#include "klock.h"
#include "tlb.h"
#include "percpu.h"

#define PCI_ADDRESS 0x0CF8
#define PCI_DATA 0x0CFC
#define VIRTIO_VENDOR 0x1AF4
#define VIRTIO_BLK_DEVICE 0x1001
#define VIRTIO_STATUS_ACK 1
#define VIRTIO_STATUS_DRIVER 2
#define VIRTIO_STATUS_DRIVER_OK 4
#define VIRTIO_BLK_F_FLUSH (1u << 9)
#define VIRTIO_BLK_T_IN 0u
#define VIRTIO_BLK_T_OUT 1u
#define VIRTIO_BLK_T_FLUSH 4u
#define VIRTQ_MAX_SIZE 256
#define DESC_NEXT 1
#define DESC_WRITE 2
#define VIRTIO_MSI_CONFIG_VECTOR 20 /* existem só com MSI-X ligado */
#define VIRTIO_MSI_QUEUE_VECTOR 22
#define VIRTIO_NO_VECTOR 0xFFFFu
#define PCI_CAP_MSIX 0x11u
#define MSI_ADDRESS_BASE 0xFEE00000u
#define MSIX_TABLE_LIMIT 0x400000000ull /* fora do mapa de identidade (16 GiB) */
#define COMPLETION_KEY 0x5649524f00000001ull /* "VIRO" */
#define IO_TIMEOUT_TICKS 800u /* 8 seconds with the 100 Hz PIT. */
/* O FLUSH espera o fsync do hospedeiro, que pode ter muito a gravar; esgotar
 * o prazo desliga o disco (ver o fim de transfer), então ele é folgado. */
#define FLUSH_TIMEOUT_TICKS 12000u /* 2 minutos */
#define BOOT_POLL_LIMIT 100000000u
#define RUNTIME_POLL_LIMIT 1000000000u

typedef struct __attribute__((packed)) {
    uint64_t address;
    uint32_t length;
    uint16_t flags;
    uint16_t next;
} virtq_desc_t;

typedef struct __attribute__((packed)) {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} virtio_blk_request_t;

static uint8_t queue_memory[16384] __attribute__((aligned(4096)));
static virtq_desc_t *queue_desc;
static volatile uint16_t *avail_index;
static uint16_t *avail_ring;
static volatile uint16_t *used_index;
static uint16_t queue_size;
static virtio_blk_request_t request;
static uint8_t request_data[VIRTIO_BLK_MAX_READ_BLOCKS * 1024u] __attribute__((aligned(16)));
static volatile uint8_t request_status;
static uint16_t io_base;
static uint8_t ready;
static uint8_t flush_supported;
static int last_error;
static uint64_t stat_requests, stat_bytes, stat_cycles;
/* Com MSI-X, cada pedido concluído gera uma interrupção que incrementa
 * `completions` e acorda quem espera. */
static uint8_t irq_enabled, irq_attempted;
static uint8_t pci_bus, pci_device, pci_function;
static volatile uint32_t completions;
static volatile uint32_t irq_waiting;

static inline void outb(uint16_t port, uint8_t value)
{ __asm__ volatile("outb %0,%1" : : "a"(value), "Nd"(port)); }
static inline uint8_t inb(uint16_t port)
{ uint8_t value; __asm__ volatile("inb %1,%0" : "=a"(value) : "Nd"(port)); return value; }
static inline void outw(uint16_t port, uint16_t value)
{ __asm__ volatile("outw %0,%1" : : "a"(value), "Nd"(port)); }
static inline uint16_t inw(uint16_t port)
{ uint16_t value; __asm__ volatile("inw %1,%0" : "=a"(value) : "Nd"(port)); return value; }
static inline void outl(uint16_t port, uint32_t value)
{ __asm__ volatile("outl %0,%1" : : "a"(value), "Nd"(port)); }

static inline uint32_t inl(uint16_t port)
{ uint32_t value; __asm__ volatile("inl %1,%0" : "=a"(value) : "Nd"(port)); return value; }

static uint32_t pci_read(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset)
{
    uint32_t address = 0x80000000u | ((uint32_t)bus << 16) |
                       ((uint32_t)device << 11) | ((uint32_t)function << 8) |
                       (offset & 0xFCu);
    __asm__ volatile("outl %0,%1" : : "a"(address), "d"((uint16_t)PCI_ADDRESS));
    uint32_t value;
    __asm__ volatile("inl %1,%0" : "=a"(value) : "d"((uint16_t)PCI_DATA));
    return value;
}

static void pci_write(uint8_t bus, uint8_t device, uint8_t function,
                      uint8_t offset, uint32_t value)
{
    uint32_t address = 0x80000000u | ((uint32_t)bus << 16) |
                       ((uint32_t)device << 11) | ((uint32_t)function << 8) |
                       (offset & 0xFCu);
    __asm__ volatile("outl %0,%1" : : "a"(address), "d"((uint16_t)PCI_ADDRESS));
    __asm__ volatile("outl %0,%1" : : "a"(value), "d"((uint16_t)PCI_DATA));
}

static int find_device(uint8_t *bus_out, uint8_t *device_out, uint8_t *function_out)
{
    /* The current QEMU machine presents its storage controller on bus zero. */
    for (uint16_t bus = 0; bus < 1; ++bus) {
        for (uint8_t device = 0; device < 32; ++device) {
            uint32_t id0 = pci_read((uint8_t)bus, device, 0, 0);
            if ((uint16_t)id0 == 0xFFFF) continue;
            uint8_t funcs = (pci_read((uint8_t)bus, device, 0, 0x0C) & 0x00800000u) ? 8 : 1;
            for (uint8_t function = 0; function < funcs; ++function) {
                uint32_t id = function ? pci_read((uint8_t)bus, device, function, 0) : id0;
                if ((uint16_t)id == VIRTIO_VENDOR && (uint16_t)(id >> 16) == VIRTIO_BLK_DEVICE) {
                    *bus_out = (uint8_t)bus; *device_out = device; *function_out = function;
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* Liga o MSI-X do dispositivo com a entrada 0 apontando para o LAPIC desta
 * CPU (o BSP, no boot) no vetor VIRTIO_BLK_VECTOR. Devolve 0 se não houver
 * MSI-X utilizável; aí o driver segue só com polling. */
static int msix_enable(uint8_t bus, uint8_t device, uint8_t function)
{
    if (!lapic_active()) return 0;
    if (!((pci_read(bus, device, function, 0x04) >> 16) & 0x10u)) return 0;
    uint8_t cap = (uint8_t)(pci_read(bus, device, function, 0x34) & 0xFCu);
    for (unsigned int guard = 0; cap && guard < 48; ++guard) {
        uint32_t header = pci_read(bus, device, function, cap);
        if ((header & 0xFFu) == PCI_CAP_MSIX) break;
        cap = (uint8_t)((header >> 8) & 0xFCu);
    }
    if (!cap) return 0;
    uint32_t header = pci_read(bus, device, function, cap);
    uint32_t table = pci_read(bus, device, function, (uint8_t)(cap + 4));
    uint8_t bir = (uint8_t)(table & 7u);
    if (bir > 5) return 0;
    uint32_t bar = pci_read(bus, device, function, (uint8_t)(0x10 + 4 * bir));
    if (bar & 1u) return 0;
    uint64_t base = bar & ~0xFull;
    if ((bar & 6u) == 4u && bir < 5)
        base |= (uint64_t)pci_read(bus, device, function, (uint8_t)(0x14 + 4 * bir)) << 32;
    base += table & ~7u;
    if (!base || base >= MSIX_TABLE_LIMIT) return 0;
    volatile uint32_t *entry = (volatile uint32_t *)(uintptr_t)base;
    entry[0] = MSI_ADDRESS_BASE | ((lapic_id() & 0xFFu) << 12);
    entry[1] = 0;
    entry[2] = VIRTIO_BLK_VECTOR;
    entry[3] = 0; /* desmascarada */
    uint32_t control = ((header >> 16) | 0x8000u) & ~0x4000u; /* liga, sem máscara global */
    pci_write(bus, device, function, cap, (header & 0xFFFFu) | (control << 16));
    return 1;
}

void virtio_blk_irq_handler(void)
{
    __atomic_add_fetch(&completions, 1, __ATOMIC_RELEASE);
    lapic_eoi();
    if (!__atomic_load_n(&irq_waiting, __ATOMIC_ACQUIRE)) return;
    /* Acordar mexe na tabela de tarefas (código C que pode usar SSE) e pega
     * o kernel lock; a interrupção pode ter chegado no meio de código de
     * usuário ou do kernel, então o estado de FPU é preservado. */
    cpu_local_t *cpu = this_cpu();
    __asm__ volatile("fxsave %0" : "=m"(cpu->fpu_scratch));
    (void)task_wake_key(COMPLETION_KEY, MAIOS_TASK_LIMIT);
    __asm__ volatile("fxrstor %0" : : "m"(cpu->fpu_scratch));
}

int virtio_blk_irq_enabled(void) { return irq_enabled; }

/* O disco é montado antes de o LAPIC e a IDT do escalonador existirem; o
 * MSI-X é ligado no primeiro pedido depois disso, entre dois pedidos (quem
 * chama segura o fs lock, então nada está em voo).
 * Com MSI-X ligado aparecem os registradores de vetor (e a configuração do
 * dispositivo se desloca, mas este driver não a lê). Se o dispositivo
 * recusar o vetor, ele volta a ler 0xFFFF e o driver fica no polling. */
static void irq_setup(void)
{
    irq_attempted = 1;
    if (!msix_enable(pci_bus, pci_device, pci_function)) return;
    outw(io_base + VIRTIO_MSI_CONFIG_VECTOR, VIRTIO_NO_VECTOR);
    outw(io_base + 14, 0);
    outw(io_base + VIRTIO_MSI_QUEUE_VECTOR, 0);
    irq_enabled = inw(io_base + VIRTIO_MSI_QUEUE_VECTOR) == 0;
    if (!irq_enabled) outw(io_base + VIRTIO_MSI_QUEUE_VECTOR, VIRTIO_NO_VECTOR);
}

static uint32_t dma_address(const void *pointer)
{ return (uint32_t)(uintptr_t)pointer; }

static int transfer(uint32_t type, uint32_t sector, uint8_t *data, uint32_t length)
{
    int write = type == VIRTIO_BLK_T_OUT, flush = type == VIRTIO_BLK_T_FLUSH;
    if (!ready || length > sizeof(request_data) || (length & 511u) || !length != flush) return 0;
    last_error = 0;
    request.type = type;
    request.reserved = 0;
    request.sector = sector;
    request_status = 0xFF;
    if (write) for (uint32_t i = 0; i < length; ++i) request_data[i] = data[i];

    queue_desc[0] = (virtq_desc_t){ dma_address(&request), sizeof(request), DESC_NEXT,
                                    (uint16_t)(flush ? 2 : 1) }; /* FLUSH não leva dados */
    queue_desc[1] = (virtq_desc_t){ dma_address(request_data), length,
                                    (uint16_t)(DESC_NEXT | (write ? 0 : DESC_WRITE)), 2 };
    queue_desc[2] = (virtq_desc_t){ dma_address((const void *)&request_status), 1, DESC_WRITE, 0 };
    /* Capture completion before publishing the request: the device can finish
       immediately after the notify, so reading this afterward can miss it. */
    uint16_t previous = *used_index;
    uint16_t slot = (uint16_t)(*avail_index % queue_size);
    avail_ring[slot] = 0;
    __asm__ volatile("" : : : "memory");
    ++*avail_index;
    __asm__ volatile("" : : : "memory");
    outw(io_base + 16, 0);

    /* A espera não segura o kernel lock: o pedido e o resto do estado do
       disco são protegidos pelo fs lock (quem chama o segura), então as
       outras CPUs seguem rodando enquanto o dispositivo trabalha.
       Primeiro gira um pouco (leituras levam dezenas de microssegundos);
       se demorar, dorme um tick por vez e deixa a CPU para outras tarefas.
       Um número fixo de voltas pode acabar antes de a thread de I/O do QEMU
       rodar, então o limite é por tempo quando o relógio já anda. */
    uint64_t started = scheduler_ticks();
    uint64_t tsc_started = __builtin_ia32_rdtsc();
    ++stat_requests;
    stat_bytes += length;
    int timed = started != 0;
    uint64_t timeout = flush ? FLUSH_TIMEOUT_TICKS : IO_TIMEOUT_TICKS;
    uint64_t spin_cycles = tsc_frequency() / 10000u; /* ~100 us */
    uint32_t poll_limit = timed ? RUNTIME_POLL_LIMIT : BOOT_POLL_LIMIT;
    uint32_t held = kernel_lock_release_all();
    uint64_t spin_start = __builtin_ia32_rdtsc();
    int done = 0;
    for (uint32_t spins = 0; spins < poll_limit; ++spins) {
        __asm__ volatile("pause" : : : "memory");
        if (*used_index != previous) { done = 1; break; }
        if ((spins & 63u) != 63u) continue;
        tlb_poll();
        if (timed && scheduler_ticks() - started >= timeout) break;
        if (timed && spin_cycles && __builtin_ia32_rdtsc() - spin_start > spin_cycles &&
            held && scheduler_can_block()) {
            /* Dormir exige o kernel lock (o escalonador o passa adiante). Uma
               seção crítica de quem chama (execve) é suspensa na espera. */
            kernel_lock_reacquire(held);
            uint64_t critical = scheduler_critical_suspend();
            while (*used_index == previous &&
                   scheduler_ticks() - started < timeout) {
                if (!irq_enabled) { task_sleep_one_tick(); continue; }
                /* Lê o contador antes de conferir o anel: uma interrupção
                   entre as duas leituras faz o bloqueio voltar na hora. O
                   prazo de 2 ticks cobre uma interrupção perdida. */
                uint32_t seen = __atomic_load_n(&completions, __ATOMIC_ACQUIRE);
                if (*used_index != previous) break;
                __atomic_add_fetch(&irq_waiting, 1, __ATOMIC_ACQ_REL);
                (void)task_block_on_if_u32_unchanged(COMPLETION_KEY, &completions, seen,
                                                     scheduler_ticks() + 2);
                __atomic_sub_fetch(&irq_waiting, 1, __ATOMIC_ACQ_REL);
            }
            scheduler_critical_resume(critical);
            done = *used_index != previous;
            held = kernel_lock_release_all();
            break;
        }
    }
    kernel_lock_reacquire(held);
    if (done) {
        stat_cycles += __builtin_ia32_rdtsc() - tsc_started;
        if (request_status != 0) { last_error = 5; return 0; }
        if (!write) for (uint32_t i = 0; i < length; ++i) data[i] = request_data[i];
        return 1;
    }
    /* The device may still own the request and its DMA buffer. Later callers
       must not rewrite them, even when retrying a different disk operation. */
    ready = 0;
    last_error = 6;
    return 0;
}

int virtio_blk_init(void)
{
    ready = 0;
    last_error = 0;
    uint8_t bus, device, function;
    if (!find_device(&bus, &device, &function)) { last_error = 1; return 0; }
    uint32_t bar = pci_read(bus, device, function, 0x10);
    if (bar == 0xFFFFFFFFu || !(bar & 1u) || !(bar & ~3u)) { last_error = 2; return 0; }
    io_base = (uint16_t)(bar & ~3u);
    uint32_t command = pci_read(bus, device, function, 0x04);
    /* I/O (registradores legados), memória (tabela MSI-X) e bus master, com
       INTx desligado (bit 10): o driver usa MSI-X ou polling, e a linha INTx
       é compartilhada (no QEMU, com o e1000). Ligada, ela ficaria em nível
       alto para sempre, porque ninguém lê o ISR para baixá-la. */
    pci_write(bus, device, function, 0x04, (command & 0xFFFFu) | 0x0407u);
    (void)inb(io_base + 19); /* ISR: lê e limpa o que ficou pendente */

    outb(io_base + 18, 0);
    outb(io_base + 18, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);
    /* Só FLUSH é negociado: o formato básico dos pedidos não muda. Com ele o
       dispositivo pode guardar escritas num cache volátil, que só
       virtio_blk_flush() torna duráveis; sem ele, cada escrita já é durável. */
    uint32_t features = inl(io_base) & VIRTIO_BLK_F_FLUSH;
    outl(io_base + 4, features);
    flush_supported = features != 0;
    outw(io_base + 14, 0);
    queue_size = inw(io_base + 12);
    if (queue_size < 3 || queue_size > VIRTQ_MAX_SIZE) { last_error = 3; return 0; }
    for (uint32_t i = 0; i < sizeof(queue_memory); ++i) queue_memory[i] = 0;
    queue_desc = (virtq_desc_t *)queue_memory;
    uint32_t avail_offset = (uint32_t)queue_size * sizeof(virtq_desc_t);
    avail_index = (volatile uint16_t *)(queue_memory + avail_offset + 2);
    avail_ring = (uint16_t *)(queue_memory + avail_offset + 4);
    uint32_t used_offset = (avail_offset + 4u + (uint32_t)queue_size * sizeof(uint16_t) + 4095u) & ~4095u;
    used_index = (volatile uint16_t *)(queue_memory + used_offset + 2);
    outl(io_base + 8, dma_address(queue_memory) >> 12);
    pci_bus = bus; pci_device = device; pci_function = function;
    irq_enabled = irq_attempted = 0;
    if (inb(io_base + 18) & 0x80u) { last_error = 4; return 0; }
    outb(io_base + 18, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_DRIVER_OK);
    ready = 1;
    return 1;
}

static int transfer_with_retry(uint32_t sector, uint8_t *data, uint32_t length, int write)
{
    fs_lock_enter();
    if (!irq_attempted && ready && lapic_active() && scheduler_ticks()) irq_setup();
    int result = 0;
    for (uint8_t attempt = 0; ready && attempt < 3; ++attempt) {
        result = transfer(write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN, sector, data, length);
        if (result) break;
    }
    fs_lock_leave();
    return result;
}

int virtio_blk_read_sector(uint32_t sector, uint8_t data[512])
{
    return transfer_with_retry(sector, data, 512, 0);
}
int virtio_blk_write_sector(uint32_t sector, const uint8_t data[512])
{
    return transfer_with_retry(sector, (uint8_t *)data, 512, 1);
}
int virtio_blk_read_block(uint32_t first_sector, uint8_t data[1024])
{
    return transfer_with_retry(first_sector, data, 1024, 0);
}
int virtio_blk_read_blocks(uint32_t first_sector, uint32_t count, uint8_t *data)
{
    if (!count || count > VIRTIO_BLK_MAX_READ_BLOCKS) return 0;
    return transfer_with_retry(first_sector, data, count * 1024u, 0);
}
int virtio_blk_write_blocks(uint32_t first_sector, uint32_t count, const uint8_t *data)
{
    if (!count || count > VIRTIO_BLK_MAX_READ_BLOCKS) return 0;
    return transfer_with_retry(first_sector, (uint8_t *)data, count * 1024u, 1);
}
int virtio_blk_write_block(uint32_t first_sector, const uint8_t data[1024])
{
    return transfer_with_retry(first_sector, (uint8_t *)data, 1024, 1);
}
int virtio_blk_flush(void)
{
    fs_lock_enter();
    /* Sem nova tentativa: depois de um FLUSH que falhou, o hospedeiro pode já
       ter descartado os dados, e repetir daria um sucesso falso. */
    int result = ready && (!flush_supported || transfer(VIRTIO_BLK_T_FLUSH, 0, 0, 0));
    fs_lock_leave();
    return result;
}
int virtio_blk_last_error(void) { return last_error; }
void virtio_blk_stats(uint64_t *requests, uint64_t *bytes, uint64_t *cycles)
{
    *requests = stat_requests;
    *bytes = stat_bytes;
    *cycles = stat_cycles;
}
