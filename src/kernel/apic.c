#include <stdint.h>
#include "apic.h"

/* Local APIC (xAPIC via MMIO ou x2APIC via MSR), 8259 e PIT.
 *
 * O escalonador usa o LAPIC timer em modo periódico no vetor TIMER_VECTOR.
 * O PIT continua existindo só como referência de tempo: o canal 2 (o do
 * alto-falante, que não gera interrupção) calibra o LAPIC timer e implementa
 * pit_delay_us(), usada na partida dos APs. */

#define MSR_APIC_BASE 0x1Bu
#define APIC_BASE_ENABLE (1u << 11)
#define APIC_BASE_X2APIC (1u << 10)
#define X2APIC_MSR_BASE 0x800u

#define LAPIC_ID 0x020u
#define LAPIC_TPR 0x080u
#define LAPIC_EOI 0x0B0u
#define LAPIC_SVR 0x0F0u
#define LAPIC_ESR 0x280u
#define LAPIC_ICR_LOW 0x300u
#define LAPIC_ICR_HIGH 0x310u
#define LAPIC_LVT_TIMER 0x320u
#define LAPIC_LVT_ERROR 0x370u
#define LAPIC_TIMER_INITIAL 0x380u
#define LAPIC_TIMER_CURRENT 0x390u
#define LAPIC_TIMER_DIVIDE 0x3E0u

#define LAPIC_SVR_ENABLE 0x100u
#define LVT_MASKED (1u << 16)
#define LVT_TIMER_PERIODIC (1u << 17)
#define ICR_DELIVERY_PENDING (1u << 12)
#define ICR_LEVEL_ASSERT (1u << 14)
#define ICR_INIT (5u << 8)
#define ICR_STARTUP (6u << 8)
#define TIMER_DIVIDE_BY_16 0x3u

#define PIT_FREQUENCY 1193182u
#define PIT_CALIBRATION_US 10000u
#define PIT_CALIBRATION_ROUNDS 3u

static volatile uint32_t *lapic_mmio;
static int lapic_x2;
static int lapic_ready;
static uint64_t lapic_ticks_per_second;
static uint32_t lapic_timer_period;
static timer_source_t active_source = TIMER_SOURCE_PIT;

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0,%1" : : "a"(value), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1,%0" : "=a"(value) : "Nd"(port));
    return value;
}

static uint64_t read_msr(uint32_t msr)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static void write_msr(uint32_t msr, uint64_t value)
{
    __asm__ volatile("wrmsr" : : "c"(msr), "a"((uint32_t)value),
                     "d"((uint32_t)(value >> 32)) : "memory");
}

static uint32_t lapic_read(uint32_t reg)
{
    if (lapic_x2) return (uint32_t)read_msr(X2APIC_MSR_BASE + (reg >> 4));
    return lapic_mmio[reg / 4];
}

static void lapic_write(uint32_t reg, uint32_t value)
{
    if (lapic_x2) write_msr(X2APIC_MSR_BASE + (reg >> 4), value);
    else lapic_mmio[reg / 4] = value;
}

/* ---- 8259 ---------------------------------------------------------------- */

static void pic_remap_and_mask(void)
{
    outb(0x20, 0x11); outb(0xA0, 0x11);
    outb(0x21, 0x20); outb(0xA1, 0x28);
    outb(0x21, 0x04); outb(0xA1, 0x02);
    outb(0x21, 0x01); outb(0xA1, 0x01);
    outb(0x21, 0xFF); outb(0xA1, 0xFF);
}

/* ---- PIT canal 2 --------------------------------------------------------- */

/* Programa o canal 2 em modo 0 (one-shot) com o gate baixo; a contagem só
 * começa em pit_ch2_go(). */
static void pit_ch2_arm(uint16_t count)
{
    outb(0x61, (uint8_t)(inb(0x61) & ~0x03u)); /* gate baixo, alto-falante desligado */
    outb(0x43, 0xB0);                           /* canal 2, lo/hi, modo 0, binário */
    outb(0x42, (uint8_t)count);
    outb(0x42, (uint8_t)(count >> 8));
}

static void pit_ch2_go(void)
{
    outb(0x61, (uint8_t)((inb(0x61) & ~0x02u) | 0x01u));
}

static int pit_ch2_done(void)
{
    return (inb(0x61) & 0x20u) != 0;
}

static uint16_t pit_count_for_us(uint32_t microseconds)
{
    uint64_t count = ((uint64_t)microseconds * PIT_FREQUENCY + 999999u) / 1000000u;
    if (count < 1) count = 1;
    if (count > 0xFFFF) count = 0xFFFF;
    return (uint16_t)count;
}

void pit_delay_us(uint32_t microseconds)
{
    while (microseconds) {
        uint32_t chunk = microseconds > 50000u ? 50000u : microseconds;
        pit_ch2_arm(pit_count_for_us(chunk));
        pit_ch2_go();
        while (!pit_ch2_done()) __asm__ volatile("pause");
        microseconds -= chunk;
    }
}

/* ---- LAPIC --------------------------------------------------------------- */

static int cpu_has_apic(void)
{
    uint32_t eax = 1, ebx, ecx = 0, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    return (edx & (1u << 9)) != 0;
}

/* Liga o LAPIC da CPU atual: habilitação global, vetor espúrio e TPR 0. */
static void lapic_enable_local(void)
{
    uint64_t base = read_msr(MSR_APIC_BASE);
    if (!(base & APIC_BASE_ENABLE)) write_msr(MSR_APIC_BASE, base | APIC_BASE_ENABLE);
    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_LVT_ERROR, LVT_MASKED);
    lapic_write(LAPIC_LVT_TIMER, LVT_MASKED | TIMER_VECTOR);
    lapic_write(LAPIC_SVR, LAPIC_SVR_ENABLE | LAPIC_SPURIOUS_VECTOR);
    lapic_write(LAPIC_ESR, 0);
    lapic_write(LAPIC_ESR, 0);
}

static int lapic_init_bsp(void)
{
    if (!cpu_has_apic()) return 0;
    uint64_t base = read_msr(MSR_APIC_BASE);
    lapic_x2 = (base & APIC_BASE_X2APIC) != 0;
    if (!lapic_x2) {
        uint64_t physical = base & 0x000FFFFFFFFFF000ull;
        /* boot.s mapeia por identidade os primeiros 16 GiB. */
        if (!physical || physical >= 0x400000000ull) return 0;
        lapic_mmio = (volatile uint32_t *)(uintptr_t)physical;
    }
    lapic_enable_local();
    lapic_ready = 1;
    return 1;
}

/* Mede quantos ticks do LAPIC timer (divisor 16) cabem em
 * PIT_CALIBRATION_US e devolve a mediana de algumas rodadas. */
void lapic_timer_start_local(void);

static uint64_t lapic_timer_calibrate(void)
{
    uint32_t samples[PIT_CALIBRATION_ROUNDS];
    lapic_write(LAPIC_TIMER_DIVIDE, TIMER_DIVIDE_BY_16);
    lapic_write(LAPIC_LVT_TIMER, LVT_MASKED | TIMER_VECTOR);
    for (unsigned int round = 0; round < PIT_CALIBRATION_ROUNDS; ++round) {
        pit_ch2_arm(pit_count_for_us(PIT_CALIBRATION_US));
        lapic_write(LAPIC_TIMER_INITIAL, 0xFFFFFFFFu);
        pit_ch2_go();
        while (!pit_ch2_done()) __asm__ volatile("pause");
        uint32_t remaining = lapic_read(LAPIC_TIMER_CURRENT);
        lapic_write(LAPIC_TIMER_INITIAL, 0);
        samples[round] = 0xFFFFFFFFu - remaining;
    }
    for (unsigned int i = 1; i < PIT_CALIBRATION_ROUNDS; ++i)
        for (unsigned int j = i; j > 0 && samples[j - 1] > samples[j]; --j) {
            uint32_t swap = samples[j]; samples[j] = samples[j - 1]; samples[j - 1] = swap;
        }
    return (uint64_t)samples[PIT_CALIBRATION_ROUNDS / 2] * 1000000u / PIT_CALIBRATION_US;
}

static int lapic_timer_start(unsigned int hz)
{
    uint64_t frequency = lapic_timer_calibrate();
    uint64_t period = frequency / hz;
    if (period < 1000u || period > 0xFFFFFFFFu) return 0;
    lapic_ticks_per_second = frequency;
    lapic_timer_period = (uint32_t)period;
    lapic_timer_start_local();
    return 1;
}

/* Todos os LAPICs do pacote contam no mesmo clock de barramento, então o
 * período calibrado pelo BSP vale para os APs. */
void lapic_timer_start_local(void)
{
    if (!lapic_ready || !lapic_timer_period) return;
    lapic_write(LAPIC_TIMER_DIVIDE, TIMER_DIVIDE_BY_16);
    lapic_write(LAPIC_LVT_TIMER, LVT_TIMER_PERIODIC | TIMER_VECTOR);
    lapic_write(LAPIC_TIMER_INITIAL, lapic_timer_period);
}

/* Ciclos de TSC por segundo, medidos com o canal 2 do PIT (mediana). O
 * relógio do escalonador vem do TSC: contar interrupções perde ticks sempre
 * que a CPU fica com IF=0 (esperando o kernel lock, por exemplo). */
static uint64_t tsc_hz;

static void tsc_calibrate(void)
{
    uint64_t samples[PIT_CALIBRATION_ROUNDS];
    for (unsigned int round = 0; round < PIT_CALIBRATION_ROUNDS; ++round) {
        pit_ch2_arm(pit_count_for_us(PIT_CALIBRATION_US));
        uint64_t start = __builtin_ia32_rdtsc();
        pit_ch2_go();
        while (!pit_ch2_done()) __asm__ volatile("pause");
        samples[round] = __builtin_ia32_rdtsc() - start;
    }
    for (unsigned int i = 1; i < PIT_CALIBRATION_ROUNDS; ++i)
        for (unsigned int j = i; j > 0 && samples[j - 1] > samples[j]; --j) {
            uint64_t swap = samples[j]; samples[j] = samples[j - 1]; samples[j - 1] = swap;
        }
    uint64_t hz = samples[PIT_CALIBRATION_ROUNDS / 2] * 1000000u / PIT_CALIBRATION_US;
    /* Abaixo de 100 MHz o valor não é confiável: fica sem TSC. */
    tsc_hz = hz >= 100000000u ? hz : 0;
}

uint64_t tsc_frequency(void) { return tsc_hz; }

static void pit_periodic_start(unsigned int hz)
{
    uint32_t divisor = PIT_FREQUENCY / hz;
    outb(0x43, 0x36);
    outb(0x40, (uint8_t)divisor);
    outb(0x40, (uint8_t)(divisor >> 8));
    outb(0x21, 0xFE); /* só IRQ0 */
}

timer_source_t timer_init(unsigned int hz)
{
    pic_remap_and_mask();
    tsc_calibrate();
    if (lapic_init_bsp() && lapic_timer_start(hz)) {
        active_source = TIMER_SOURCE_LAPIC;
    } else {
        active_source = TIMER_SOURCE_PIT;
        pit_periodic_start(hz);
    }
    return active_source;
}

timer_source_t timer_source(void) { return active_source; }

void lapic_eoi(void)
{
    lapic_write(LAPIC_EOI, 0);
}

void timer_eoi(void)
{
    if (active_source == TIMER_SOURCE_LAPIC) lapic_eoi();
    else outb(0x20, 0x20);
}

int lapic_active(void) { return lapic_ready; }

uint64_t lapic_timer_frequency(void) { return lapic_ticks_per_second; }

uint32_t lapic_id(void)
{
    uint32_t id = lapic_read(LAPIC_ID);
    return lapic_x2 ? id : id >> 24;
}

void lapic_init_ap(void)
{
    if (lapic_ready) lapic_enable_local();
}

static int lapic_send_ipi(uint32_t apic_id, uint32_t command)
{
    if (!lapic_ready) return 0;
    if (lapic_x2) {
        write_msr(X2APIC_MSR_BASE + (LAPIC_ICR_LOW >> 4),
                  ((uint64_t)apic_id << 32) | command);
        return 1;
    }
    if (apic_id > 0xFFu) return 0;
    lapic_write(LAPIC_ESR, 0);
    lapic_write(LAPIC_ICR_HIGH, apic_id << 24);
    lapic_write(LAPIC_ICR_LOW, command);
    for (unsigned int spin = 0; spin < 1000000u; ++spin) {
        if (!(lapic_read(LAPIC_ICR_LOW) & ICR_DELIVERY_PENDING)) return 1;
        __asm__ volatile("pause");
    }
    return 0;
}

int lapic_send_init(uint32_t apic_id)
{
    return lapic_send_ipi(apic_id, ICR_INIT | ICR_LEVEL_ASSERT);
}

int lapic_send_startup(uint32_t apic_id, uint8_t vector_page)
{
    return lapic_send_ipi(apic_id, ICR_STARTUP | vector_page);
}

int lapic_send_ipi_vector(uint32_t apic_id, uint8_t vector)
{
    /* No x2APIC o WRMSR no ICR não serializa: as escritas anteriores (PTEs,
     * pedidos de shootdown) precisam estar visíveis antes do IPI. */
    __asm__ volatile("mfence" : : : "memory");
    return lapic_send_ipi(apic_id, ICR_LEVEL_ASSERT | vector);
}
