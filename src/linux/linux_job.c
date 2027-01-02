#include <stdint.h>
#include "linux_job.h"
#include "linux_signal.h"
#include "memory.h"
#include "scheduler.h"

#define EPERM 1
#define ESRCH 3
#define EIO 5
#define EACCES 13
#define EFAULT 14
#define EINVAL 22
#define ENOTTY 25

typedef struct {
    uint32_t group, session;
    uint32_t lost_foreground; /* líder: grupo que estava no terminal que sumiu */
    uint8_t executed; /* já fez execve: o pai não muda mais o grupo dele */
} linux_job_t;

/* Índice pid - 1. Um processo encerrado mantém os seus até o wait. */
static linux_job_t jobs[MAIOS_TASK_LIMIT];
linux_tty_t linux_console_ttys[LINUX_CONSOLES + 1], linux_pty_ttys[LINUX_PTYS];

static const linux_siginfo_t from_kernel = { .code = 0x80 }; /* SI_KERNEL */

static uint32_t current_pid(void)
{
    uint32_t pid = linux_task_pid(task_current_id());
    return pid && pid <= MAIOS_TASK_LIMIT ? pid : 1u;
}

/* O i-ésimo terminal: os consoles e depois os ptys. 0: acabaram. */
static linux_tty_t *tty_at(unsigned int i)
{
    return i < LINUX_CONSOLES ? &linux_console_ttys[i] :
           i < LINUX_CONSOLES + LINUX_PTYS ? &linux_pty_ttys[i - LINUX_CONSOLES] : 0;
}

void linux_job_start(uint32_t pid, linux_tty_t *tty)
{
    jobs[0] = (linux_job_t){ .group = 1, .session = 1, .executed = 1 }; /* o init */
    jobs[pid - 1u] = (linux_job_t){ .group = pid, .session = pid, .executed = 1 };
    if (tty) *tty = (linux_tty_t){ .session = pid, .foreground = pid };
}

void linux_job_fork(uint32_t parent, uint32_t child)
{
    jobs[child - 1u] = jobs[parent - 1u];
    jobs[child - 1u].executed = 0;
    jobs[child - 1u].lost_foreground = 0;
}

void linux_job_exec(uint32_t pid) { jobs[pid - 1u].executed = 1; }
void linux_job_reap(uint32_t pid) { jobs[pid - 1u] = (linux_job_t){0}; }

void linux_job_hold_ids(void)
{
    static uint8_t used[MAIOS_TASK_LIMIT + 1u];
    for (unsigned int i = 0; i <= MAIOS_TASK_LIMIT; ++i) used[i] = 0;
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i)
        used[jobs[i].group] = used[jobs[i].session] = used[jobs[i].lost_foreground] = 1;
    const linux_tty_t *tty;
    for (unsigned int i = 0; (tty = tty_at(i)); ++i) used[tty->foreground] = used[tty->session] = 1;
    for (unsigned int i = 1; i < MAIOS_TASK_LIMIT; ++i) task_hold_slot(i, used[i + 1u]);
}

uint32_t linux_job_group(uint32_t pid) { return jobs[pid - 1u].group; }

int linux_job_orphaned(uint32_t group)
{
    for (uint32_t pid = 1; pid <= MAIOS_TASK_LIMIT; ++pid) {
        if (jobs[pid - 1u].group != group || !linux_process_alive(pid)) continue;
        uint32_t parent = linux_process_parent(pid);
        if (parent && linux_process_alive(parent) && jobs[parent - 1u].group != group &&
            jobs[parent - 1u].session == jobs[pid - 1u].session) return 0;
    }
    return 1;
}

int64_t linux_job_signal(uint32_t group, uint32_t number, const linux_siginfo_t *info)
{
    int64_t result = -ESRCH;
    if (!group) return result;
    for (uint32_t pid = 1; pid <= MAIOS_TASK_LIMIT; ++pid) {
        if (jobs[pid - 1u].group != group || !linux_process_exists(pid)) continue;
        result = 0;
        if (number && linux_process_alive(pid)) (void)linux_signal_send_process(pid, number, info);
    }
    return result;
}

static void hang_up(uint32_t group)
{
    (void)linux_job_signal(group, LINUX_SIGHUP, &from_kernel);
    (void)linux_job_signal(group, LINUX_SIGCONT, &from_kernel);
}

static void hang_up_if_stranded(uint32_t group)
{
    if (!linux_job_orphaned(group)) return;
    for (uint32_t pid = 1; pid <= MAIOS_TASK_LIMIT; ++pid)
        if (jobs[pid - 1u].group == group && linux_process_alive(pid) &&
            linux_signal_stopped(pid)) { hang_up(group); return; }
}

/* a mantém b fora da orfandade? */
static int links(uint32_t a, uint32_t b)
{
    return a && b && jobs[a - 1u].session == jobs[b - 1u].session &&
           jobs[a - 1u].group != jobs[b - 1u].group;
}

static void release_tty(linux_tty_t *tty)
{
    uint32_t foreground = tty->foreground;
    *tty = (linux_tty_t){0};
    hang_up(foreground);
}

void linux_job_exit(uint32_t pid)
{
    if (jobs[pid - 1u].session == pid) {
        linux_tty_t *tty;
        for (unsigned int i = 0; (tty = tty_at(i)); ++i) if (tty->session == pid) release_tty(tty);
        hang_up(jobs[pid - 1u].lost_foreground);
    }
    if (links(linux_process_parent(pid), pid)) hang_up_if_stranded(jobs[pid - 1u].group);
    for (uint32_t child = 1; child <= MAIOS_TASK_LIMIT; ++child)
        if (linux_process_alive(child) && linux_process_parent(child) == pid && links(pid, child))
            hang_up_if_stranded(jobs[child - 1u].group);
}

/* ---- Syscalls -------------------------------------------------------------- */

static int group_in_session(uint32_t group, uint32_t session)
{
    for (uint32_t pid = 1; pid <= MAIOS_TASK_LIMIT; ++pid)
        if (jobs[pid - 1u].group == group && jobs[pid - 1u].session == session) return 1;
    return 0;
}

int64_t linux_setpgid(uint64_t user_pid, uint64_t user_group)
{
    uint32_t self = current_pid();
    int32_t pid = (int32_t)user_pid, group = (int32_t)user_group;
    if (group < 0) return -EINVAL;
    if (!pid) pid = (int32_t)self;
    if (!group) group = pid;
    if (pid < 0 || !linux_process_exists((uint64_t)pid)) return -ESRCH;
    linux_job_t *job = &jobs[pid - 1];
    if ((uint32_t)pid != self) {
        if (linux_process_parent((uint32_t)pid) != self) return -ESRCH;
        if (job->session != jobs[self - 1u].session) return -EPERM;
        if (job->executed) return -EACCES;
    }
    if (job->session == (uint32_t)pid) return -EPERM; /* líder de sessão */
    if (group != pid && !group_in_session((uint32_t)group, job->session)) return -EPERM;
    job->group = (uint32_t)group;
    return 0;
}

static linux_job_t *find_job(uint64_t user_pid)
{
    int32_t pid = (int32_t)user_pid;
    if (!pid) return &jobs[current_pid() - 1u];
    return pid > 0 && linux_process_exists((uint64_t)pid) ? &jobs[pid - 1] : 0;
}

int64_t linux_getpgid(uint64_t pid)
{
    const linux_job_t *job = find_job(pid);
    return job ? (int64_t)job->group : -ESRCH;
}

int64_t linux_getsid(uint64_t pid)
{
    const linux_job_t *job = find_job(pid);
    return job ? (int64_t)job->session : -ESRCH;
}

int64_t linux_setsid(void)
{
    uint32_t pid = current_pid();
    for (unsigned int i = 0; i < MAIOS_TASK_LIMIT; ++i)
        if (jobs[i].group == pid) return -EPERM; /* já dá nome a um grupo */
    jobs[pid - 1u].group = jobs[pid - 1u].session = pid;
    return pid;
}

/* ---- Terminal ---------------------------------------------------------------- */

linux_tty_t *linux_session_tty(uint32_t session)
{
    linux_tty_t *tty;
    for (unsigned int i = 0; session && (tty = tty_at(i)); ++i) if (tty->session == session) return tty;
    return 0;
}

linux_tty_t *linux_tty_current(void) { return linux_session_tty(jobs[current_pid() - 1u].session); }

uint32_t linux_tty_device(const linux_tty_t *tty)
{
    if (tty >= linux_pty_ttys && tty < linux_pty_ttys + LINUX_PTYS)
        return LINUX_PTY_DEVICE + (uint32_t)(tty - linux_pty_ttys);
    return LINUX_CONSOLE_DEVICE + (uint32_t)(tty - linux_console_ttys);
}

void linux_tty_opened(linux_tty_t *tty)
{
    uint32_t pid = current_pid();
    if (tty->session || jobs[pid - 1u].session != pid || linux_tty_current()) return;
    *tty = (linux_tty_t){ .session = pid, .foreground = jobs[pid - 1u].group };
}

int64_t linux_tty_access(const linux_tty_t *tty, uint32_t number)
{
    const linux_job_t *job = &jobs[current_pid() - 1u];
    while (tty->session && tty->session == job->session &&
           tty->foreground && tty->foreground != job->group) {
        if (linux_signal_refused(number)) return number == LINUX_SIGTTIN ? -EIO : 0;
        if (linux_job_orphaned(job->group)) return -EIO;
        (void)linux_job_signal(job->group, number, &from_kernel);
        /* Parado aqui dentro; ao continuar, confere de novo. */
        if (linux_signal_interrupted()) return -LINUX_ERESTARTSYS;
    }
    return 0;
}

void linux_tty_hangup(linux_tty_t *tty)
{
    uint32_t leader = tty->session, foreground = tty->foreground;
    *tty = (linux_tty_t){0};
    if (!leader || !linux_process_alive(leader)) return;
    jobs[leader - 1u].lost_foreground = foreground;
    (void)linux_signal_send_process(leader, LINUX_SIGHUP, &from_kernel);
    (void)linux_signal_send_process(leader, LINUX_SIGCONT, &from_kernel);
}

int64_t linux_tty_job_ioctl(linux_tty_t *tty, int master, uint64_t request, uint64_t argument)
{
    uint32_t pid = current_pid();
    const linux_job_t *job = &jobs[pid - 1u];
    int controlling = tty->session && tty->session == job->session;
    if (request == 0x540eu) { /* TIOCSCTTY */
        if (controlling) return 0;
        if (tty->session || job->session != pid || linux_tty_current()) return -EPERM;
        *tty = (linux_tty_t){ .session = pid, .foreground = job->group };
        return 0;
    }
    if (request == 0x5422u) { /* TIOCNOTTY */
        if (!controlling) return -ENOTTY;
        if (job->session == pid) release_tty(tty);
        return 0;
    }
    if (request == 0x540fu || request == 0x5429u) { /* TIOCGPGRP / TIOCGSID */
        if (!controlling && !(master && tty->session)) return -ENOTTY;
        uint32_t id = request == 0x540fu ? tty->foreground : tty->session;
        return memory_copy_to_user(argument, &id, sizeof(id)) ? 0 : -EFAULT;
    }
    if (request == 0x5410u) { /* TIOCSPGRP */
        int32_t group;
        int64_t allowed = linux_tty_access(tty, LINUX_SIGTTOU);
        if (allowed) return allowed;
        if (!controlling) return -ENOTTY;
        if (!memory_copy_from_user(&group, argument, sizeof(group))) return -EFAULT;
        if (group < 0) return -EINVAL;
        if (!group_in_session((uint32_t)group, job->session)) return group ? -EPERM : -ESRCH;
        tty->foreground = (uint32_t)group;
        return 0;
    }
    return 1;
}
