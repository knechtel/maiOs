#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "linux_fs.h"
#include "linux_object.h"
#include "linux_signal.h"
#include "linux_socket.h"
#include "memory.h"
#include "scheduler.h"

#define EBADF 9
#define EAGAIN 11
#define EFAULT 14
#define EEXIST 17
#define EINVAL 22
#define ENFILE 23
#define EMFILE 24
#define ENOTTY 25
#define ENOSPC 28
#define ENXIO 6
#define EPIPE 32

#define POLLIN 0x001u
#define POLLOUT 0x004u
#define POLLERR 0x008u
#define POLLHUP 0x010u

#define O_WRONLY 1u
#define O_RDWR 2u
#define O_NONBLOCK 0x800u
#define O_CLOEXEC 0x80000u

#define OBJECT_COUNT 240u /* como SOCKET_COUNT: cada um ocupa um socket */
#define FIFO_COUNT 32u
#define FIFO_SIZE 65536u
#define PIPE_BUF 4096u
#define INOTIFY_COUNT 16u
#define INOTIFY_QUEUE_SIZE 65536u
#define WATCH_COUNT 4096u

#define NS_PER_SECOND 1000000000ll

extern int64_t maios_realtime_offset(void);

enum { OBJECT_FREE, OBJECT_FIFO, OBJECT_TIMER, OBJECT_SIGNALS, OBJECT_INOTIFY };

typedef struct {
    uint8_t type;
    uint8_t access;        /* FIFO: O_ACCMODE */
    uint8_t index;         /* fifos[] ou inotifies[] */
    uint8_t alone;         /* FIFO: não havia escritor na abertura */
    uint32_t partner;      /* FIFO: contador da outra ponta na abertura */
    uint8_t armed, realtime; /* timer */
    int64_t deadline, interval; /* timer: ns no relógio dele */
    uint64_t signals;
} object_t;

typedef struct {
    linux_object_stat_t file;
    uint32_t head, size;
    uint16_t openings, readers, writers; /* openings 0: livre */
    uint32_t reader_count, writer_count; /* aberturas até hoje */
    uint8_t forgotten;
} fifo_t;

/* struct inotify_event; o nome, com zeros até um múltiplo de 16, vem depois. */
typedef struct { int32_t watch; uint32_t mask, cookie, length; } inotify_record_t;

typedef struct {
    uint8_t used;
    int32_t next_watch;
    uint32_t size, last; /* bytes na fila e início do último evento */
} inotify_t;

typedef struct {
    uint64_t key;        /* 0: livre */
    uint32_t mask;
    int32_t number;
    uint8_t inotify;
} watch_t;

static object_t objects[OBJECT_COUNT];
static fifo_t fifos[FIFO_COUNT];
static uint8_t fifo_data[FIFO_COUNT][FIFO_SIZE];
static inotify_t inotifies[INOTIFY_COUNT];
static uint8_t inotify_queues[INOTIFY_COUNT][INOTIFY_QUEUE_SIZE];
static watch_t watches[WATCH_COUNT];
static unsigned int watch_end; /* as vigias em uso estão antes daqui */

static object_t *object_get(unsigned int handle, unsigned int type)
{
    if (!handle || handle > OBJECT_COUNT || objects[handle - 1u].type != type) return 0;
    return &objects[handle - 1u];
}

static int64_t object_create(unsigned int type)
{
    for (unsigned int i = 0; i < OBJECT_COUNT; ++i) {
        if (objects[i].type) continue;
        objects[i] = (object_t){ .type = (uint8_t)type };
        return (int64_t)i + 1;
    }
    return -ENFILE;
}

void linux_object_reset(void)
{
    memset(objects, 0, sizeof(objects));
    memset(fifos, 0, sizeof(fifos));
    memset(inotifies, 0, sizeof(inotifies));
    memset(watches, 0, sizeof(watches));
    watch_end = 0;
}

/* ---- FIFO ---------------------------------------------------------------- */

int64_t linux_fifo_open(const linux_object_stat_t *file, unsigned int access, int nonblock)
{
    fifo_t *fifo = 0, *unused = 0;
    if (access > O_RDWR) return -EINVAL;
    for (unsigned int i = 0; i < FIFO_COUNT && !fifo; ++i) {
        if (!fifos[i].openings) { if (!unused) unused = &fifos[i]; }
        else if (!fifos[i].forgotten && fifos[i].file.device == file->device &&
                 fifos[i].file.inode == file->inode) fifo = &fifos[i];
    }
    if (access == O_WRONLY && nonblock && (!fifo || !fifo->readers)) return -ENXIO;
    if (!fifo && !unused) return -ENFILE;
    int64_t handle = object_create(OBJECT_FIFO);
    if (handle < 0) return handle;
    if (!fifo) {
        fifo = unused;
        *fifo = (fifo_t){ .file = *file };
    }
    object_t *object = &objects[handle - 1];
    object->index = (uint8_t)(fifo - fifos);
    object->access = (uint8_t)access;
    object->alone = access == O_WRONLY ? !fifo->readers : !fifo->writers;
    object->partner = access == O_WRONLY ? fifo->reader_count : fifo->writer_count;
    ++fifo->openings;
    if (access != O_WRONLY) { ++fifo->readers; ++fifo->reader_count; }
    if (access) { ++fifo->writers; ++fifo->writer_count; }
    io_event_signal();
    return handle;
}

int linux_fifo_has_partner(unsigned int handle)
{
    const object_t *object = object_get(handle, OBJECT_FIFO);
    if (!object || object->access == O_RDWR || !object->alone) return 1;
    const fifo_t *fifo = &fifos[object->index];
    return object->partner != (object->access == O_WRONLY ? fifo->reader_count : fifo->writer_count);
}

void linux_fifo_forget(uint64_t device, uint64_t inode)
{
    for (unsigned int i = 0; i < FIFO_COUNT; ++i)
        if (fifos[i].openings && fifos[i].file.device == device && fifos[i].file.inode == inode)
            fifos[i].forgotten = 1;
}

static void fifo_release(const object_t *object)
{
    fifo_t *fifo = &fifos[object->index];
    if (object->access != O_WRONLY) --fifo->readers;
    if (object->access) --fifo->writers;
    if (!--fifo->openings) *fifo = (fifo_t){0}; /* o que ninguém leu se perde */
}

static uint32_t fifo_poll(const object_t *object, unsigned int handle)
{
    const fifo_t *fifo = &fifos[object->index];
    uint32_t events = 0;
    if (object->access != O_WRONLY) {
        if (fifo->size) events |= POLLIN;
        /* Sem fim de arquivo enquanto nenhum escritor apareceu. */
        if (!fifo->writers && linux_fifo_has_partner(handle)) events |= POLLHUP;
    }
    if (object->access) {
        if (fifo->size <= FIFO_SIZE - PIPE_BUF) events |= POLLOUT;
        if (!fifo->readers) events |= POLLERR;
    }
    return events;
}

static int64_t fifo_read(const object_t *object, uint64_t buffer, uint64_t count)
{
    fifo_t *fifo = &fifos[object->index];
    const uint8_t *data = fifo_data[object->index];
    if (object->access == O_WRONLY) return -EBADF;
    if (!count) return 0;
    if (!fifo->size) return fifo->writers ? -EAGAIN : 0;
    uint32_t length = count < fifo->size ? (uint32_t)count : fifo->size;
    uint32_t first = FIFO_SIZE - fifo->head;
    if (first > length) first = length;
    if (!memory_copy_to_user(buffer, data + fifo->head, first) ||
        (first < length && !memory_copy_to_user(buffer + first, data, length - first))) return -EFAULT;
    /* Pouco espaço antes da leitura: um escritor pode estar esperando. */
    if (fifo->size > FIFO_SIZE - PIPE_BUF) io_event_signal();
    fifo->head = (fifo->head + length) % FIFO_SIZE;
    fifo->size -= length;
    return length;
}

static int64_t fifo_write(const object_t *object, uint64_t buffer, uint64_t count, int whole)
{
    fifo_t *fifo = &fifos[object->index];
    uint8_t *data = fifo_data[object->index];
    if (!object->access) return -EBADF;
    if (!count) return 0;
    if (!fifo->readers) return -EPIPE;
    uint32_t space = FIFO_SIZE - fifo->size;
    if (space < (whole ? count : 1u)) return -EAGAIN;
    uint32_t length = count < space ? (uint32_t)count : space;
    uint32_t tail = (fifo->head + fifo->size) % FIFO_SIZE, first = FIFO_SIZE - tail;
    if (first > length) first = length;
    if (!memory_copy_from_user(data + tail, buffer, first) ||
        (first < length && !memory_copy_from_user(data, buffer + first, length - first))) return -EFAULT;
    fifo->size += length;
    io_event_signal();
    return length;
}

/* ---- timerfd ------------------------------------------------------------- */

static int64_t timer_now(const object_t *timer)
{
    return (int64_t)scheduler_time_ns() + (timer->realtime ? maios_realtime_offset() * NS_PER_SECOND : 0);
}

/* Vezes que o timer venceu desde a última leitura. */
static uint64_t timer_expirations(const object_t *timer)
{
    int64_t now = timer_now(timer);
    if (!timer->armed || now < timer->deadline) return 0;
    return timer->interval ? (uint64_t)((now - timer->deadline) / timer->interval) + 1u : 1u;
}

static int64_t timer_read(object_t *timer, uint64_t buffer, uint64_t count)
{
    if (count < sizeof(uint64_t)) return -EINVAL;
    uint64_t expirations = timer_expirations(timer);
    if (!expirations) return -EAGAIN;
    if (!memory_copy_to_user(buffer, &expirations, sizeof(expirations))) return -EFAULT;
    if (timer->interval) timer->deadline += (int64_t)expirations * timer->interval;
    else timer->armed = 0;
    return sizeof(expirations);
}

/* struct itimerspec: {intervalo, valor}, cada um em segundos e ns. */
static int64_t timer_get(const object_t *timer, uint64_t user_value)
{
    int64_t left = 0, value[4];
    if (timer->armed) {
        left = timer->deadline - timer_now(timer);
        if (left <= 0) left = timer->interval ? timer->interval - (-left) % timer->interval : 0;
    }
    value[0] = timer->interval / NS_PER_SECOND;
    value[1] = timer->interval % NS_PER_SECOND;
    value[2] = left / NS_PER_SECOND;
    value[3] = left % NS_PER_SECOND;
    return memory_copy_to_user(user_value, value, sizeof(value)) ? 0 : -EFAULT;
}

static int timer_nanoseconds(int64_t seconds, int64_t nanoseconds, int64_t *result)
{
    if (seconds < 0 || nanoseconds < 0 || nanoseconds >= NS_PER_SECOND) return 0;
    /* Metade do alcance de int64 (146 anos), para as somas não transbordarem. */
    const int64_t limit = INT64_MAX / 2;
    *result = seconds >= limit / NS_PER_SECOND ? limit : seconds * NS_PER_SECOND + nanoseconds;
    return 1;
}

static int64_t timer_set(object_t *timer, uint64_t flags, uint64_t user_new, uint64_t user_old)
{
    int64_t value[4], interval, first;
    if (flags & ~3ull) return -EINVAL; /* TFD_TIMER_ABSTIME e CANCEL_ON_SET: o relógio nunca é acertado */
    if (!memory_copy_from_user(value, user_new, sizeof(value))) return -EFAULT;
    if (!timer_nanoseconds(value[0], value[1], &interval) ||
        !timer_nanoseconds(value[2], value[3], &first)) return -EINVAL;
    int64_t error = user_old ? timer_get(timer, user_old) : 0;
    if (error) return error;
    timer->armed = first != 0;
    timer->interval = interval;
    timer->deadline = flags & 1u ? first : timer_now(timer) + first;
    io_event_signal(); /* quem já espera confere o prazo novo */
    return 0;
}

/* ---- signalfd ------------------------------------------------------------ */

static int64_t signals_read(const object_t *object, uint64_t buffer, uint64_t count)
{
    uint8_t record[LINUX_SIGNALFD_RECORD];
    uint64_t done = 0;
    if (count < sizeof(record)) return -EINVAL;
    while (count - done >= sizeof(record) && linux_signal_take(object->signals, record)) {
        if (!memory_copy_to_user(buffer + done, record, sizeof(record)))
            return done ? (int64_t)done : -EFAULT;
        done += sizeof(record);
    }
    return done ? (int64_t)done : -EAGAIN;
}

/* ---- inotify ------------------------------------------------------------- */

#define IN_ALL_EVENTS 0xfffu
#define IN_Q_OVERFLOW 0x4000u
#define IN_IGNORED 0x8000u
#define IN_ONLYDIR 0x01000000u
#define IN_DONT_FOLLOW 0x02000000u
#define IN_EXCL_UNLINK 0x04000000u
#define IN_MASK_CREATE 0x10000000u
#define IN_MASK_ADD 0x20000000u
#define IN_ONESHOT 0x80000000u

static void inotify_queue(unsigned int index, int32_t number, uint32_t mask, uint32_t cookie, const char *name)
{
    inotify_t *inotify = &inotifies[index];
    uint8_t *queue = inotify_queues[index];
    inotify_record_t record = { .watch = number, .mask = mask, .cookie = cookie }, last;
    size_t name_length = name ? strlen(name) : 0;
    if (name) record.length = (uint32_t)(name_length + sizeof(record)) & ~(uint32_t)(sizeof(record) - 1u);
    if (inotify->size) {
        /* Um evento igual ao último ainda não lido não se repete. */
        memcpy(&last, queue + inotify->last, sizeof(last));
        if (!memcmp(&last, &record, sizeof(last)) &&
            (!name || !strcmp((const char *)queue + inotify->last + sizeof(last), name))) return;
        if (last.mask == IN_Q_OVERFLOW) return;
    }
    /* Guarda lugar para o aviso de que a fila encheu. */
    if (inotify->size + 2u * sizeof(record) + record.length > INOTIFY_QUEUE_SIZE) {
        record = (inotify_record_t){ .watch = -1, .mask = IN_Q_OVERFLOW };
        name_length = 0;
    }
    inotify->last = inotify->size;
    memcpy(queue + inotify->size, &record, sizeof(record));
    memset(queue + inotify->size + sizeof(record), 0, record.length);
    if (name_length) memcpy(queue + inotify->size + sizeof(record), name, name_length);
    inotify->size += (uint32_t)sizeof(record) + record.length;
    io_event_signal();
}

static void watch_remove(watch_t *watch)
{
    inotify_queue(watch->inotify, watch->number, IN_IGNORED, 0, 0);
    *watch = (watch_t){0};
    while (watch_end && !watches[watch_end - 1u].key) --watch_end;
}

void linux_inotify_event(uint64_t key, uint32_t mask, uint32_t cookie, const char *name, int removed)
{
    if (!key) return;
    for (unsigned int i = 0; i < watch_end; ++i) {
        watch_t *watch = &watches[i];
        if (watch->key != key || !(watch->mask & mask & IN_ALL_EVENTS)) continue;
        if (name && removed && (watch->mask & IN_EXCL_UNLINK)) continue;
        inotify_queue(watch->inotify, watch->number, mask, cookie, name);
        if (watch->mask & IN_ONESHOT) watch_remove(watch);
    }
}

void linux_inotify_deleted(uint64_t key)
{
    if (!key) return;
    linux_inotify_event(key, IN_DELETE_SELF, 0, 0, 0);
    for (unsigned int i = 0; i < watch_end; ++i)
        if (watches[i].key == key) watch_remove(&watches[i]);
}

static void inotify_release(unsigned int index)
{
    for (unsigned int i = 0; i < watch_end; ++i)
        if (watches[i].key && watches[i].inotify == index) watches[i] = (watch_t){0};
    while (watch_end && !watches[watch_end - 1u].key) --watch_end;
    inotifies[index] = (inotify_t){0};
}

/* Só eventos inteiros. */
static int64_t inotify_read(unsigned int index, uint64_t buffer, uint64_t count)
{
    inotify_t *inotify = &inotifies[index];
    uint8_t *queue = inotify_queues[index];
    uint32_t length = 0;
    if (!inotify->size) return -EAGAIN;
    while (length < inotify->size) {
        inotify_record_t record;
        memcpy(&record, queue + length, sizeof(record));
        if (length + sizeof(record) + record.length > count) break;
        length += (uint32_t)sizeof(record) + record.length;
    }
    if (!length) return -EINVAL;
    if (!memory_copy_to_user(buffer, queue, length)) return -EFAULT;
    inotify->size -= length;
    memmove(queue, queue + length, inotify->size);
    inotify->last = inotify->size ? inotify->last - length : 0;
    return length;
}

static int64_t inotify_create(void)
{
    unsigned int index = 0;
    while (index < INOTIFY_COUNT && inotifies[index].used) ++index;
    if (index == INOTIFY_COUNT) return -EMFILE;
    int64_t handle = object_create(OBJECT_INOTIFY);
    if (handle < 0) return handle;
    objects[handle - 1].index = (uint8_t)index;
    inotifies[index] = (inotify_t){ .used = 1, .next_watch = 1 };
    return handle;
}

static int64_t inotify_add(unsigned int index, uint64_t user_path, uint32_t mask)
{
    uint64_t key;
    if (!(mask & IN_ALL_EVENTS) || ((mask & IN_MASK_ADD) && (mask & IN_MASK_CREATE))) return -EINVAL;
    int64_t error = linux_fs_watch_key(user_path, !(mask & IN_DONT_FOLLOW), (mask & IN_ONLYDIR) != 0, &key);
    if (error) return error;
    watch_t *unused = 0;
    uint32_t kept = mask & (IN_ALL_EVENTS | IN_EXCL_UNLINK | IN_ONESHOT);
    for (unsigned int i = 0; i < WATCH_COUNT; ++i) {
        watch_t *watch = &watches[i];
        if (!watch->key) {
            if (!unused) unused = watch;
            if (i >= watch_end) break;
        } else if (watch->key == key && watch->inotify == index) {
            if (mask & IN_MASK_CREATE) return -EEXIST;
            watch->mask = mask & IN_MASK_ADD ? watch->mask | kept : kept;
            return watch->number;
        }
    }
    if (!unused) return -ENOSPC;
    *unused = (watch_t){ .key = key, .mask = kept, .number = inotifies[index].next_watch++,
                         .inotify = (uint8_t)index };
    if ((unsigned int)(unused - watches) >= watch_end) watch_end = (unsigned int)(unused - watches) + 1u;
    return unused->number;
}

static int64_t inotify_remove(unsigned int index, int32_t number)
{
    for (unsigned int i = 0; i < watch_end; ++i)
        if (watches[i].key && watches[i].inotify == index && watches[i].number == number) {
            watch_remove(&watches[i]);
            return 0;
        }
    return -EINVAL;
}

/* ---- Descritores --------------------------------------------------------- */

void linux_object_release(unsigned int handle)
{
    if (!handle || handle > OBJECT_COUNT) return;
    object_t *object = &objects[handle - 1u];
    if (object->type == OBJECT_FIFO) fifo_release(object);
    else if (object->type == OBJECT_INOTIFY) inotify_release(object->index);
    *object = (object_t){0};
    io_event_signal();
}

uint32_t linux_object_poll(unsigned int handle)
{
    const object_t *object = &objects[handle - 1u];
    switch (object->type) {
    case OBJECT_FIFO: return fifo_poll(object, handle);
    case OBJECT_TIMER: return timer_expirations(object) ? POLLIN : 0;
    case OBJECT_SIGNALS: return linux_signal_waiting(object->signals) ? POLLIN : 0;
    case OBJECT_INOTIFY: return inotifies[object->index].size ? POLLIN : 0;
    default: return 0;
    }
}

int64_t linux_object_read(unsigned int handle, uint64_t buffer, uint64_t count)
{
    object_t *object = &objects[handle - 1u];
    switch (object->type) {
    case OBJECT_FIFO: return fifo_read(object, buffer, count);
    case OBJECT_TIMER: return timer_read(object, buffer, count);
    case OBJECT_SIGNALS: return signals_read(object, buffer, count);
    case OBJECT_INOTIFY: return inotify_read(object->index, buffer, count);
    default: return -EBADF;
    }
}

int64_t linux_object_write(unsigned int handle, uint64_t buffer, uint64_t count, int whole)
{
    const object_t *object = &objects[handle - 1u];
    if (object->type == OBJECT_FIFO) return fifo_write(object, buffer, count, whole);
    return object->type == OBJECT_INOTIFY ? -EBADF : -EINVAL; /* o do inotify é só leitura */
}

int linux_object_available(unsigned int handle)
{
    const object_t *object = &objects[handle - 1u];
    if (object->type == OBJECT_FIFO) return (int)fifos[object->index].size;
    if (object->type == OBJECT_INOTIFY) return (int)inotifies[object->index].size;
    return -ENOTTY;
}

unsigned int linux_object_access(unsigned int handle)
{
    const object_t *object = &objects[handle - 1u];
    return object->type == OBJECT_FIFO ? object->access : object->type == OBJECT_INOTIFY ? 0 : O_RDWR;
}

void linux_object_stat(unsigned int handle, linux_object_stat_t *stat)
{
    const object_t *object = &objects[handle - 1u];
    if (object->type == OBJECT_FIFO) *stat = fifos[object->index].file;
    else *stat = (linux_object_stat_t){ .device = 3, .inode = 0x7fd00000u + handle, .mode = 0600 };
}

const char *linux_object_name(unsigned int handle)
{
    switch (objects[handle - 1u].type) {
    case OBJECT_TIMER: return "anon_inode:[timerfd]";
    case OBJECT_SIGNALS: return "anon_inode:[signalfd]";
    case OBJECT_INOTIFY: return "anon_inode:inotify";
    default: return 0;
    }
}

/* ---- Syscalls ------------------------------------------------------------ */

/* O objeto de um descritor: -EBADF se não está aberto, -EINVAL se é de outro tipo. */
static int64_t descriptor_object(uint64_t fd, unsigned int type, object_t **object)
{
    if (!linux_socket_fd_valid(fd)) return linux_fs_fd_valid(fd) ? -EINVAL : -EBADF;
    *object = object_get(linux_socket_object(fd), type);
    return *object ? 0 : -EINVAL;
}

int64_t linux_object_syscall(uint64_t number, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    object_t *object = 0;
    int64_t handle, error;
    uint64_t flags = number == 283 ? a2 : number == 289 ? a4 : number == 294 ? a1 : 0;
    switch (number) {
    case 283: /* timerfd_create */
        if (a1 != 0 && a1 != 1 && (a1 < 7 || a1 > 9)) return -EINVAL;
        if (flags & ~(uint64_t)(O_NONBLOCK | O_CLOEXEC)) return -EINVAL;
        handle = object_create(OBJECT_TIMER);
        /* CLOCK_REALTIME e CLOCK_REALTIME_ALARM; os outros contam do boot. */
        if (handle > 0) objects[handle - 1].realtime = a1 == 0 || a1 == 8;
        break;
    case 286: /* timerfd_settime */
        error = descriptor_object(a1, OBJECT_TIMER, &object);
        return error ? error : timer_set(object, a2, a3, a4);
    case 287: /* timerfd_gettime */
        error = descriptor_object(a1, OBJECT_TIMER, &object);
        return error ? error : timer_get(object, a2);
    case 282: case 289: { /* signalfd, signalfd4 */
        uint64_t set;
        if (a3 != sizeof(set) || (flags & ~(uint64_t)(O_NONBLOCK | O_CLOEXEC))) return -EINVAL;
        if (!memory_copy_from_user(&set, a2, sizeof(set))) return -EFAULT;
        set &= ~(1ull << (LINUX_SIGKILL - 1u) | 1ull << (LINUX_SIGSTOP - 1u));
        if ((int32_t)a1 != -1) { /* troca o conjunto de um que já existe */
            error = descriptor_object((uint32_t)a1, OBJECT_SIGNALS, &object);
            if (error) return error;
            object->signals = set;
            io_event_signal();
            return (int64_t)(uint32_t)a1;
        }
        handle = object_create(OBJECT_SIGNALS);
        if (handle > 0) objects[handle - 1].signals = set;
        break;
    }
    case 253: case 294: /* inotify_init, inotify_init1 */
        if (flags & ~(uint64_t)(O_NONBLOCK | O_CLOEXEC)) return -EINVAL;
        handle = inotify_create();
        break;
    case 254: /* inotify_add_watch */
        error = descriptor_object(a1, OBJECT_INOTIFY, &object);
        return error ? error : inotify_add(object->index, a2, (uint32_t)a3);
    case 255: /* inotify_rm_watch */
        error = descriptor_object(a1, OBJECT_INOTIFY, &object);
        return error ? error : inotify_remove(object->index, (int32_t)a2);
    default: return -38;
    }
    return handle < 0 ? handle : linux_socket_install_object((unsigned int)handle, flags);
}
