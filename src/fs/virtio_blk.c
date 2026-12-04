#include "virtio_blk.h"
#include "scheduler.h"

#define PCI_ADDRESS 0x0CF8
#define PCI_DATA 0x0CFC
#define VIRTIO_VENDOR 0x1AF4
#define VIRTIO_BLK_DEVICE 0x1001
#define VIRTIO_STATUS_ACK 1
#define VIRTIO_STATUS_DRIVER 2
#define VIRTIO_STATUS_DRIVER_OK 4
#define VIRTQ_MAX_SIZE 256
#define DESC_NEXT 1
#define DESC_WRITE 2
#define IO_TIMEOUT_TICKS 800u /* 8 seconds with the 100 Hz PIT. */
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
static int last_error;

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

static uint32_t dma_address(const void *pointer)
{ return (uint32_t)(uintptr_t)pointer; }

static int transfer(uint32_t sector, uint8_t *data, uint32_t length, int write)
{
    if (!ready || !length || length > sizeof(request_data) || (length & 511u)) return 0;
    last_error = 0;
    request.type = write ? 1u : 0u;
    request.reserved = 0;
    request.sector = sector;
    request_status = 0xFF;
    if (write) for (uint32_t i = 0; i < length; ++i) request_data[i] = data[i];

    queue_desc[0] = (virtq_desc_t){ dma_address(&request), sizeof(request), DESC_NEXT, 1 };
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

    /* A fixed spin count can expire before the QEMU I/O thread is scheduled.
       The PIT may be unavailable during boot or in interrupt-masked syscalls. */
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0" : "=r"(flags));
    uint64_t started = scheduler_ticks();
    int timed = started != 0 && (flags & 0x200u);
    uint32_t poll_limit = timed ? RUNTIME_POLL_LIMIT : BOOT_POLL_LIMIT;
    for (uint32_t spins = 0; spins < poll_limit; ++spins) {
        __asm__ volatile("pause" : : : "memory");
        if (*used_index != previous) {
            if (request_status != 0) { last_error = 5; return 0; }
            if (!write) for (uint32_t i = 0; i < length; ++i) data[i] = request_data[i];
            return 1;
        }
        if (timed && (spins & 1023u) == 1023u &&
            scheduler_ticks() - started >= IO_TIMEOUT_TICKS) break;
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
    pci_write(bus, device, function, 0x04, (command & 0xFFFFu) | 0x0005u);

    outb(io_base + 18, 0);
    outb(io_base + 18, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);
    /* Negotiate no optional features: use the baseline block request format. */
    outl(io_base + 4, 0);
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
    if (inb(io_base + 18) & 0x80u) { last_error = 4; return 0; }
    outb(io_base + 18, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_DRIVER_OK);
    ready = 1;
    return 1;
}

static int transfer_with_retry(uint32_t sector, uint8_t *data, uint32_t length, int write)
{
    scheduler_critical_enter();
    int result = 0;
    for (uint8_t attempt = 0; ready && attempt < 3; ++attempt) {
        result = transfer(sector, data, length, write);
        if (result) break;
    }
    scheduler_critical_leave();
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
int virtio_blk_write_block(uint32_t first_sector, const uint8_t data[1024])
{
    return transfer_with_retry(first_sector, (uint8_t *)data, 1024, 1);
}
int virtio_blk_last_error(void) { return last_error; }
