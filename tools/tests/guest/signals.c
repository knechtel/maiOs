/* Sinais no maiOS: roda DENTRO do sistema (ver tools/tests/guest_test.py), e
 * também no Linux, que serve de referência para o comportamento esperado.
 * O teste do console exige um terminal de controle (no Linux: script -qec).
 * Sem argumentos roda todos os testes; "spin", "sleep", "read", "catch" e
 * "thread" e "job" são os modos usados para testar Ctrl+C e a morte do processo raiz. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(condition) do { ++checks; if (!(condition)) { ++failures; \
    printf("FALHOU %s:%d: %s (errno %d)\n", __func__, __LINE__, #condition, errno); } } while (0)

static volatile sig_atomic_t count, last_signal, last_code, last_pid, last_value;
static volatile uintptr_t last_address;
static void record(int number, siginfo_t *info, void *context)
{
    (void)context;
    ++count;
    last_signal = number; last_code = info->si_code; last_pid = info->si_pid;
    last_value = info->si_value.sival_int;
}
static void install(int number, int flags)
{
    struct sigaction action = { .sa_sigaction = record, .sa_flags = SA_SIGINFO | flags };
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(number, &action, NULL) == 0);
    count = 0;
}
static long elapsed_ms(const struct timespec *start)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000 + (now.tv_nsec - start->tv_nsec) / 1000000;
}
static void nap(int ms)
{
    struct timespec time = { ms / 1000, ms % 1000 * 1000000L };
    while (nanosleep(&time, &time) && errno == EINTR) {}
}
static int reap(pid_t child)
{
    int status = -1;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return status;
}

static void test_basic(void)
{
    install(SIGUSR1, 0);
    CHECK(kill(getpid(), SIGUSR1) == 0);
    CHECK(count == 1 && last_signal == SIGUSR1 && last_code == SI_USER && last_pid == getpid());
    CHECK(raise(SIGUSR1) == 0 && count == 2 && last_code == SI_TKILL);
    struct sigaction old;
    CHECK(sigaction(SIGUSR1, NULL, &old) == 0 && old.sa_sigaction == record);
    CHECK(kill(getpid(), 65) < 0 && errno == EINVAL);
    CHECK(kill(190, 0) < 0 && errno == ESRCH);
    signal(SIGUSR1, SIG_IGN);
    raise(SIGUSR1);
    CHECK(count == 2);
    install(SIGUSR1, SA_RESETHAND);
    raise(SIGUSR1);
    CHECK(sigaction(SIGUSR1, NULL, &old) == 0 && old.sa_handler == SIG_DFL);
}

static void test_mask(void)
{
    sigset_t set, old, pending;
    install(SIGUSR1, 0);
    sigemptyset(&set); sigaddset(&set, SIGUSR1);
    CHECK(sigprocmask(SIG_BLOCK, &set, &old) == 0);
    raise(SIGUSR1); raise(SIGUSR1);
    CHECK(count == 0);
    CHECK(sigpending(&pending) == 0 && sigismember(&pending, SIGUSR1));
    CHECK(sigprocmask(SIG_SETMASK, &old, NULL) == 0);
    CHECK(count == 1); /* sinais comuns não acumulam */
    /* sigsuspend troca a máscara e espera sem perder o sinal já pendente. */
    sigprocmask(SIG_BLOCK, &set, &old);
    raise(SIGUSR1);
    CHECK(sigsuspend(&old) == -1 && errno == EINTR && count == 2);
    sigprocmask(SIG_SETMASK, NULL, &pending);
    CHECK(sigismember(&pending, SIGUSR1)); /* a máscara de antes voltou */
    sigprocmask(SIG_SETMASK, &old, NULL);
    /* ppoll idem. */
    sigprocmask(SIG_BLOCK, &set, &old);
    raise(SIGUSR1);
    CHECK(ppoll(NULL, 0, NULL, &old) == -1 && errno == EINTR && count == 3);
    sigprocmask(SIG_SETMASK, &old, NULL);
}

static void test_realtime(void)
{
    sigset_t set, old;
    siginfo_t info;
    int number = SIGRTMIN + 1;
    sigemptyset(&set); sigaddset(&set, number);
    sigprocmask(SIG_BLOCK, &set, &old);
    for (int i = 1; i <= 3; ++i)
        CHECK(sigqueue(getpid(), number, (union sigval){ .sival_int = i }) == 0);
    for (int i = 1; i <= 3; ++i)
        CHECK(sigwaitinfo(&set, &info) == number && info.si_code == SI_QUEUE &&
              info.si_value.sival_int == i);
    struct timespec limit = { 0, 50000000 }, start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    CHECK(sigtimedwait(&set, &info, &limit) == -1 && errno == EAGAIN);
    CHECK(elapsed_ms(&start) >= 40);
    sigprocmask(SIG_SETMASK, &old, NULL);
}

static void test_children(void)
{
    install(SIGCHLD, SA_RESTART);
    pid_t child = fork();
    if (!child) { nap(50); _exit(7); }
    int status = reap(child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 7);
    CHECK(count == 1 && last_signal == SIGCHLD && last_code == CLD_EXITED && last_pid == child);
    static const int fatal[] = { SIGTERM, SIGKILL, SIGINT, SIGHUP };
    for (unsigned i = 0; i < sizeof(fatal) / sizeof(fatal[0]); ++i) {
        child = fork();
        if (!child) for (;;) pause();
        nap(20);
        CHECK(kill(child, fatal[i]) == 0);
        status = reap(child);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == fatal[i]);
    }
    child = fork(); /* preso em cálculo, sem syscalls */
    if (!child) for (;;) __asm__ volatile("");
    nap(50);
    kill(child, SIGTERM);
    status = reap(child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    child = fork();
    if (!child) abort();
    status = reap(child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    signal(SIGCHLD, SIG_IGN); /* filhos somem sozinhos */
    child = fork();
    if (!child) _exit(0);
    CHECK(waitpid(child, &status, 0) == -1 && errno == ECHILD);
    signal(SIGCHLD, SIG_DFL);
}

static void test_restart(void)
{
    int ends[2];
    char byte;
    CHECK(pipe(ends) == 0);
    for (int restart = 0; restart < 2; ++restart) {
        install(SIGUSR1, restart ? SA_RESTART : 0);
        pid_t parent = getpid(), child = fork();
        if (!child) {
            nap(50); kill(parent, SIGUSR1);
            nap(50); (void)!write(ends[1], "x", 1);
            _exit(0);
        }
        errno = 0;
        ssize_t got = read(ends[0], &byte, 1);
        CHECK(count == 1);
        if (restart) CHECK(got == 1 && byte == 'x');
        else {
            CHECK(got == -1 && errno == EINTR);
            CHECK(read(ends[0], &byte, 1) == 1);
        }
        reap(child);
    }
    signal(SIGPIPE, SIG_DFL);
    pid_t child = fork();
    if (!child) {
        close(ends[0]);
        int own[2];
        if (pipe(own)) _exit(1);
        close(own[0]);
        (void)!write(own[1], "x", 1);
        _exit(2);
    }
    int status = reap(child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGPIPE);
    close(ends[0]); close(ends[1]);
}

static void test_select(void)
{
    int ends[2];
    char byte;
    fd_set reads;
    struct timespec start;
    CHECK(pipe(ends) == 0);
    FD_ZERO(&reads); FD_SET(ends[0], &reads);
    clock_gettime(CLOCK_MONOTONIC, &start);
    struct timeval limit = { 0, 100000 };
    CHECK(select(ends[0] + 1, &reads, NULL, NULL, &limit) == 0 && !FD_ISSET(ends[0], &reads));
    CHECK(elapsed_ms(&start) >= 80);
    install(SIGUSR1, SA_RESTART); /* select nunca recomeça */
    pid_t parent = getpid(), child = fork();
    if (!child) {
        nap(50); kill(parent, SIGUSR1);
        nap(50); (void)!write(ends[1], "x", 1);
        _exit(0);
    }
    FD_ZERO(&reads); FD_SET(ends[0], &reads);
    CHECK(select(ends[0] + 1, &reads, NULL, NULL, NULL) == -1 && errno == EINTR && count == 1);
    FD_ZERO(&reads); FD_SET(ends[0], &reads);
    CHECK(select(ends[0] + 1, &reads, NULL, NULL, NULL) == 1 && FD_ISSET(ends[0], &reads));
    CHECK(read(ends[0], &byte, 1) == 1);
    reap(child);
    close(ends[0]); close(ends[1]);
}

static void test_timers(void)
{
    struct timespec start, rest = {0};
    install(SIGALRM, 0);
    clock_gettime(CLOCK_MONOTONIC, &start);
    struct itimerval timer = { .it_value = { 0, 100000 } }, old;
    CHECK(setitimer(ITIMER_REAL, &timer, NULL) == 0);
    CHECK(nanosleep(&(struct timespec){ 5, 0 }, &rest) == -1 && errno == EINTR);
    long waited = elapsed_ms(&start);
    CHECK(count == 1 && waited >= 80 && waited < 2000 && rest.tv_sec == 4);
    alarm(1);
    CHECK(getitimer(ITIMER_REAL, &old) == 0 && (old.it_value.tv_sec || old.it_value.tv_usec));
    CHECK(alarm(0) == 1);
    /* Um timer periódico interrompe um cálculo: inteiros, xmm e flags têm de
     * sobreviver a cada entrega. */
    timer = (struct itimerval){ { 0, 10000 }, { 0, 10000 } };
    count = 0;
    setitimer(ITIMER_REAL, &timer, NULL);
    double sum = 0;
    uint64_t hash = 1, expected = 1, rounds = 0;
    while (count < 20) {
        sum = 0; hash = 1;
        for (int i = 1; i <= 20000; ++i) { sum += (double)i * 0.5; hash = hash * 6364136223846793005ull + (uint64_t)i; }
        if (!rounds++) expected = hash;
        if (sum != 100005000.0 || hash != expected) { CHECK(!"registrador corrompido"); break; }
    }
    setitimer(ITIMER_REAL, &(struct itimerval){0}, NULL);
    install(SIGUSR2, 0);
    timer_t id;
    struct sigevent event = { .sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR2,
                              .sigev_value.sival_int = 42 };
    CHECK(timer_create(CLOCK_MONOTONIC, &event, &id) == 0);
    CHECK(timer_settime(id, 0, &(struct itimerspec){ .it_value = { 0, 30000000 } }, NULL) == 0);
    pause();
    CHECK(count == 1 && last_code == SI_TIMER && last_value == 42);
    timer_delete(id);
}

static sigjmp_buf escape;
static volatile int used_altstack;
static char alternate[65536];
static void on_fault(int number, siginfo_t *info, void *raw)
{
    ucontext_t *context = raw;
    char local;
    last_signal = number; last_code = info->si_code; last_address = (uintptr_t)info->si_addr;
    used_altstack = &local >= alternate && &local < alternate + sizeof(alternate) &&
                    (context->uc_stack.ss_flags & SS_ONSTACK) == 0;
    siglongjmp(escape, 1);
}
static volatile int depth;
static __attribute__((noinline)) int overflow(int n)
{
    volatile char block[4096];
    block[0] = (char)n;
    depth = n;
    return overflow(n + 1) + block[0];
}
static void test_faults(void)
{
    struct sigaction action = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK };
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGFPE, &action, NULL);
    sigaction(SIGILL, &action, NULL);
    if (!sigsetjmp(escape, 1)) *(volatile int *)(uintptr_t)0x1234 = 1;
    CHECK(last_signal == SIGSEGV && last_code == SEGV_MAPERR && last_address == 0x1234);
    char *page = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(page != MAP_FAILED);
    (void)*(volatile char *)page;
    if (!sigsetjmp(escape, 1)) *(volatile char *)page = 1;
    CHECK(last_signal == SIGSEGV && last_address == (uintptr_t)page);
    volatile int zero = 0;
    if (!sigsetjmp(escape, 1)) { int value = 1; __asm__ volatile("cltd; idivl %1" : "+a"(value) : "m"(zero) : "edx"); }
    CHECK(last_signal == SIGFPE && last_code == FPE_INTDIV);
    if (!sigsetjmp(escape, 1)) __asm__ volatile("ud2");
    CHECK(last_signal == SIGILL);
    stack_t stack = { .ss_sp = alternate, .ss_size = sizeof(alternate) }, old;
    CHECK(sigaltstack(&stack, NULL) == 0);
    CHECK(sigaltstack(NULL, &old) == 0 && old.ss_sp == alternate && old.ss_flags == 0);
    last_signal = 0;
    if (!sigsetjmp(escape, 1)) overflow(0);
    CHECK(last_signal == SIGSEGV && used_altstack && depth > 10);
    sigaltstack(&(stack_t){ .ss_flags = SS_DISABLE }, NULL);
    signal(SIGSEGV, SIG_DFL); signal(SIGFPE, SIG_DFL); signal(SIGILL, SIG_DFL);
    pid_t child = fork();
    if (!child) { *(volatile int *)(uintptr_t)0x1234 = 1; _exit(0); }
    int status = reap(child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
}

/* Muda o contexto salvo: o programa volta com o que o handler escreveu. */
static void change_context(int number, siginfo_t *info, void *raw)
{
    (void)number; (void)info;
    ucontext_t *context = raw;
    context->uc_mcontext.gregs[REG_R12] = 0x1122334455667788;
    context->uc_mcontext.gregs[REG_RIP] += 2; /* pula o ud2 */
    __asm__ volatile("pxor %%xmm7, %%xmm7" : : : "xmm7");
}
static void test_context(void)
{
    struct sigaction action = { .sa_sigaction = change_context, .sa_flags = SA_SIGINFO };
    sigemptyset(&action.sa_mask);
    sigaction(SIGILL, &action, NULL);
    uint64_t r12, rcx = 3, r11, xmm = 0x55aa55aa;
    __asm__ volatile("movq %3, %%xmm7; movq $11, %%r11; ud2; movq %%r12, %0; movq %%r11, %2; movq %%xmm7, %3"
                     : "=&r"(r12), "+c"(rcx), "=&r"(r11), "+r"(xmm) : : "r12", "r11", "xmm7");
    CHECK(r12 == 0x1122334455667788 && rcx == 3 && r11 == 11 && xmm == 0x55aa55aa);
    signal(SIGILL, SIG_DFL);
}

static pthread_t handled_by;
static volatile int thread_ready, thread_interrupted;
static void on_thread(int number) { (void)number; handled_by = pthread_self(); ++count; }
static void *waiter(void *argument)
{
    (void)argument;
    thread_ready = 1;
    thread_interrupted = poll(NULL, 0, 5000) == -1 && errno == EINTR;
    return NULL;
}
static void *exiter(void *argument) { (void)argument; nap(30); exit(9); }
static void test_threads(void)
{
    struct sigaction action = { .sa_handler = on_thread };
    sigemptyset(&action.sa_mask);
    sigaction(SIGUSR1, &action, NULL);
    count = 0;
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, waiter, NULL) == 0);
    while (!thread_ready) nap(10);
    nap(30);
    CHECK(pthread_kill(thread, SIGUSR1) == 0);
    pthread_join(thread, NULL);
    CHECK(count == 1 && thread_interrupted && pthread_equal(handled_by, thread));
    /* Um sinal fatal leva o processo inteiro, e exit() vale de qualquer thread. */
    for (int kind = 0; kind < 2; ++kind) {
        fflush(stdout);
        pid_t child = fork();
        if (!child) {
            pthread_create(&thread, NULL, kind ? exiter : waiter, NULL);
            if (!kind) { nap(30); pthread_kill(thread, SIGTERM); }
            for (;;) pause();
        }
        int status = reap(child);
        if (kind) CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 9);
        else CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    }
    signal(SIGUSR1, SIG_DFL);
}

/* ---- Grupos de processos, sessões e controle de jobs ---- */

static volatile sig_atomic_t shell_signals;
static void on_shell_signal(int number) { (void)number; ++shell_signals; }

static pid_t spawn_sleeper(int own_group)
{
    fflush(stdout);
    pid_t child = fork();
    if (!child) { if (own_group) setpgid(0, 0); for (;;) pause(); }
    if (own_group) setpgid(child, child);
    return child;
}

static void test_groups(void)
{
    int status;
    pid_t mine = getpgrp();
    CHECK(getpgid(0) == mine && getpgid(getpid()) == mine);
    CHECK(getsid(0) > 0 && kill(0, 0) == 0);
    CHECK(getpgid(190) == -1 && errno == ESRCH);
    pid_t one = spawn_sleeper(1), two = spawn_sleeper(0), three = spawn_sleeper(0);
    CHECK(getpgid(one) == one && getpgid(two) == mine && getsid(one) == getsid(0));
    CHECK(setpgid(two, one) == 0 && getpgid(two) == one);
    CHECK(setpgid(three, 190) == -1 && errno == EPERM); /* grupo inexistente */
    CHECK(setpgid(getpid(), -1) == -1 && errno == EINVAL);
    CHECK(waitpid(-one, &status, WNOHANG) == 0);
    CHECK(kill(-one, SIGTERM) == 0);
    pid_t first = waitpid(-one, &status, 0);
    CHECK((first == one || first == two) && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    CHECK(waitpid(-one, &status, 0) == one + two - first);
    CHECK(waitpid(-one, &status, 0) == -1 && errno == ECHILD);
    CHECK(kill(-one, 0) == -1 && errno == ESRCH);
    CHECK(waitpid(three, &status, WNOHANG) == 0); /* fora do grupo: segue vivo */
    CHECK(kill(three, SIGKILL) == 0);
    CHECK(waitpid(0, &status, 0) == three && WTERMSIG(status) == SIGKILL);
    /* setsid: vale para quem não lidera grupo, e tira o terminal. */
    fflush(stdout);
    pid_t child = fork();
    if (!child) {
        if (setsid() != getpid() || getsid(0) != getpid() || getpgrp() != getpid()) _exit(1);
        if (setsid() != -1 || errno != EPERM) _exit(2);
        if (setpgid(0, 0) != -1 || errno != EPERM) _exit(3);
        if (open("/dev/tty", O_RDWR) != -1 || errno != ENXIO) _exit(4);
        _exit(0);
    }
    status = reap(child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    /* Depois do execve o pai não muda mais o grupo do filho. */
    int ends[2];
    CHECK(pipe(ends) == 0);
    fflush(stdout);
    child = fork();
    if (!child) { dup2(ends[1], 1); execl("/proc/self/exe", "signals", "sleep", NULL); execl("/signals", "signals", "sleep", NULL); _exit(9); }
    char byte;
    CHECK(read(ends[0], &byte, 1) == 1);
    CHECK(setpgid(child, child) == -1 && errno == EACCES);
    kill(child, SIGKILL); reap(child);
    close(ends[0]); close(ends[1]);
}

static void test_stop(void)
{
    int status;
    siginfo_t info;
    volatile int *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int counting = shared != MAP_FAILED;
    install(SIGCHLD, SA_RESTART);
    fflush(stdout);
    pid_t child = fork();
    if (!child) { setpgid(0, 0); for (;;) if (counting) ++shared[0]; }
    setpgid(child, child);
    nap(50);
    CHECK(kill(child, SIGSTOP) == 0);
    CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    CHECK(count == 1 && last_code == CLD_STOPPED && last_pid == child);
    CHECK(waitpid(child, &status, WUNTRACED | WNOHANG) == 0); /* relatado uma vez só */
    nap(50);
    if (counting) { int before = shared[0]; nap(100); CHECK(shared[0] == before); }
    CHECK(kill(child, SIGTERM) == 0); /* espera o SIGCONT */
    nap(50);
    CHECK(waitpid(child, &status, WNOHANG) == 0);
    CHECK(kill(child, SIGCONT) == 0);
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    /* SIGCONT relatado, SIGTSTP num grupo com pai fora dele, SIGKILL em parado. */
    child = spawn_sleeper(1);
    nap(30);
    CHECK(kill(child, SIGTSTP) == 0);
    CHECK(waitid(P_PID, child, &info, WSTOPPED) == 0 && info.si_code == CLD_STOPPED &&
          info.si_status == SIGTSTP && info.si_pid == child);
    CHECK(kill(-child, SIGCONT) == 0);
    CHECK(waitpid(child, &status, WCONTINUED) == child && WIFCONTINUED(status));
    CHECK(kill(child, SIGSTOP) == 0 && waitpid(child, &status, WUNTRACED) == child);
    CHECK(kill(child, SIGKILL) == 0);
    CHECK(waitpid(child, &status, 0) == child && WTERMSIG(status) == SIGKILL);
    /* Parar não encurta nem interrompe a espera em andamento. */
    fflush(stdout);
    child = fork();
    if (!child) {
        setpgid(0, 0);
        struct timespec start, time = { 0, 300000000 };
        clock_gettime(CLOCK_MONOTONIC, &start);
        int result = nanosleep(&time, NULL);
        long spent = elapsed_ms(&start);
        _exit(result == 0 && spent >= 280 && spent < 600 ? 0 : 1);
    }
    setpgid(child, child);
    nap(50); kill(child, SIGTSTP); nap(80); kill(child, SIGCONT);
    status = reap(child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    /* Um handler vence a ação padrão; SA_NOCLDSTOP cala o SIGCHLD. */
    install(SIGCHLD, SA_RESTART | SA_NOCLDSTOP);
    child = fork();
    if (!child) { setpgid(0, 0); signal(SIGTSTP, _exit); for (;;) pause(); }
    setpgid(child, child);
    nap(50); kill(child, SIGSTOP);
    CHECK(waitpid(child, &status, WUNTRACED) == child && count == 0);
    kill(child, SIGCONT); kill(child, SIGTSTP);
    status = reap(child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == SIGTSTP);
    signal(SIGCHLD, SIG_DFL);
    /* Todas as threads param. */
    child = fork();
    if (!child) {
        setpgid(0, 0);
        pthread_t thread;
        pthread_create(&thread, NULL, waiter, NULL);
        for (;;) if (counting) ++shared[0];
    }
    setpgid(child, child);
    nap(80); kill(child, SIGSTOP);
    CHECK(waitpid(child, &status, WUNTRACED) == child);
    nap(30);
    if (counting) { int before = shared[0]; nap(60); CHECK(shared[0] == before); }
    kill(child, SIGCONT); nap(30);
    CHECK(waitpid(child, &status, WNOHANG) == 0);
    kill(child, SIGKILL); reap(child);
    if (counting) munmap((void *)shared, 4096);
}

static void test_orphans(void)
{
    /* O filho lidera um grupo com um neto parado; quando o filho sai, o grupo
     * fica órfão e o neto recebe SIGHUP e SIGCONT. */
    int ends[2], status;
    char byte = 0;
    CHECK(pipe(ends) == 0);
    fflush(stdout);
    pid_t child = fork();
    if (!child) {
        pid_t grandchild = fork();
        if (!grandchild) { setpgid(0, 0); close(ends[0]); for (;;) pause(); }
        setpgid(grandchild, grandchild);
        nap(30);
        kill(grandchild, SIGSTOP);
        waitpid(grandchild, &status, WUNTRACED);
        _exit(WIFSTOPPED(status) ? 0 : 1);
    }
    close(ends[1]);
    status = reap(child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    struct pollfd watch = { .fd = ends[0], .events = POLLIN };
    CHECK(poll(&watch, 1, 2000) == 1 && read(ends[0], &byte, 1) == 0); /* o neto morreu */
    close(ends[0]);
    /* Num grupo órfão, SIGTSTP não para e o init adota. */
    CHECK(pipe(ends) == 0);
    child = fork();
    if (!child) {
        pid_t parent = getpid();
        if (!fork()) {
            setsid();
            while (getppid() == parent) nap(10);
            raise(SIGTSTP);
            byte = getppid() != parent ? 'o' : 'x';
            (void)!write(ends[1], &byte, 1);
            _exit(0);
        }
        _exit(0);
    }
    close(ends[1]);
    reap(child);
    CHECK(poll(&watch, 1, 2000) == 1 && read(ends[0], &byte, 1) == 1 && byte == 'o');
    close(ends[0]);
}

static void test_console(void)
{
    int status, tty = open("/dev/tty", O_RDWR);
    char byte;
    if (tty < 0) { printf("sem terminal de controle: console nao testado\n"); CHECK(!isatty(0)); return; }
    pid_t mine = getpgrp(), session = 0;
    CHECK(isatty(tty) && tcgetpgrp(tty) == mine && tcgetsid(tty) == getsid(0));
    int copy = dup(tty), high = fcntl(tty, F_DUPFD_CLOEXEC, 10);
    CHECK(copy >= 0 && high >= 10 && isatty(copy) && isatty(high));
    CHECK(fcntl(high, F_GETFD) == FD_CLOEXEC);
    CHECK(ioctl(copy, TIOCGSID, &session) == 0 && session == getsid(0));
    close(copy); close(high);
    CHECK(write(copy, "x", 1) == -1 && errno == EBADF);
    CHECK(tcsetpgrp(tty, 190) == -1);
    /* Ler do segundo plano para com SIGTTIN; em primeiro plano, não. */
    fflush(stdout);
    pid_t child = fork();
    if (!child) { setpgid(0, 0); signal(SIGHUP, SIG_DFL); (void)!read(tty, &byte, 1); _exit(7); }
    setpgid(child, child);
    CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTTIN);
    kill(child, SIGKILL); reap(child);
    /* Com SIGTTIN ignorado, EIO. */
    child = fork();
    if (!child) { setpgid(0, 0); signal(SIGTTIN, SIG_IGN); _exit(read(tty, &byte, 1) == -1 && errno == EIO ? 0 : 1); }
    setpgid(child, child);
    status = reap(child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    /* tcsetpgrp do segundo plano: SIGTTOU, a não ser que esteja bloqueado. */
    child = fork();
    if (!child) { setpgid(0, 0); tcsetpgrp(tty, getpid()); _exit(tcgetpgrp(tty) == getpid() ? 0 : 1); }
    setpgid(child, child);
    CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTTOU);
    CHECK(tcgetpgrp(tty) == mine);
    CHECK(tcsetpgrp(tty, child) == 0 && tcgetpgrp(tty) == child);
    kill(child, SIGCONT);
    status = reap(child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    signal(SIGTTOU, SIG_IGN);
    CHECK(tcsetpgrp(tty, mine) == 0 && tcgetpgrp(tty) == mine);
    signal(SIGTTOU, SIG_DFL);
    close(tty);
}

static void test_pty(void)
{
    static const struct { char key; int number; } keys[] = {
        { 3, SIGINT }, { 28, SIGQUIT }, { 26, SIGTSTP }, { 0, SIGHUP }, { 1, SIGWINCH } };
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        int ready[2], unlock = 0, number = 0, status;
        char name[32], byte;
        int master = open("/dev/ptmx", O_RDWR | O_NOCTTY);
        CHECK(master >= 0);
        if (master < 0) return;
        CHECK(ioctl(master, TIOCSPTLCK, &unlock) == 0 && ioctl(master, TIOCGPTN, &number) == 0);
        snprintf(name, sizeof(name), "/dev/pts/%d", number);
        CHECK(pipe(ready) == 0);
        fflush(stdout);
        pid_t child = fork();
        if (!child) { /* líder da sessão, com um job em primeiro plano */
            close(master);
            if (setsid() < 0) _exit(20);
            int slave = open(name, O_RDWR);
            if (slave < 0 || tcgetpgrp(slave) != getpid() || tcgetsid(slave) != getpid()) _exit(21);
            signal(SIGTTOU, SIG_IGN);
            pid_t job = fork();
            if (!job) {
                setpgid(0, 0); signal(SIGWINCH, _exit);
                for (;;) pause();
            }
            setpgid(job, job);
            if (tcsetpgrp(slave, job)) _exit(22);
            (void)!write(ready[1], "p", 1);
            waitpid(job, &status, WUNTRACED);
            int got = WIFSTOPPED(status) ? WSTOPSIG(status) : WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status);
            if (WIFSTOPPED(status)) { kill(job, SIGKILL); waitpid(job, &status, 0); }
            _exit(got == keys[i].number ? 0 : got);
        }
        close(ready[1]);
        CHECK(read(ready[0], &byte, 1) == 1);
        nap(30);
        if (keys[i].key == 0) close(master); /* o terminal sumiu */
        else if (keys[i].key == 1) { struct winsize size = { 40, 100, 0, 0 }; CHECK(ioctl(master, TIOCSWINSZ, &size) == 0); }
        else CHECK(write(master, &keys[i].key, 1) == 1);
        status = reap(child);
        int good = keys[i].key ? WIFEXITED(status) && WEXITSTATUS(status) == 0
                               : WIFSIGNALED(status) && WTERMSIG(status) == SIGHUP;
        CHECK(good);
        /* O job também morreu: ninguém mais segura o pipe. */
        struct pollfd watch = { .fd = ready[0], .events = POLLIN };
        CHECK(poll(&watch, 1, 2000) == 1 && read(ready[0], &byte, 1) == 0);
        if (!good) printf("pty tecla %d: status %x\n", keys[i].key, status);
        if (keys[i].key) close(master);
        close(ready[0]);
    }
}

/* Um shell mínimo: dá o terminal a um job, espera e o retoma. */
static int run_job_mode(void)
{
    int status;
    signal(SIGTTOU, SIG_IGN); signal(SIGINT, on_shell_signal); signal(SIGTSTP, on_shell_signal);
    pid_t job = fork();
    if (!job) {
        setpgid(0, 0); tcsetpgrp(0, getpid());
        signal(SIGTTOU, SIG_DFL); signal(SIGINT, SIG_DFL); signal(SIGTSTP, SIG_DFL);
        puts("JOB pronto");
        for (;;) sleep(1000);
    }
    setpgid(job, job);
    waitpid(job, &status, WUNTRACED);
    tcsetpgrp(0, getpgrp());
    printf("JOB parou %d\n", WIFSTOPPED(status) ? WSTOPSIG(status) : -1);
    tcsetpgrp(0, job);
    kill(-job, SIGCONT);
    puts("JOB continua");
    waitpid(job, &status, WUNTRACED);
    tcsetpgrp(0, getpgrp());
    printf("JOB morreu %d, shell viu %d\n", WIFSIGNALED(status) ? WTERMSIG(status) : -1, (int)shell_signals);
    return 4;
}

static const char *self;
static void test_exec(void)
{
    signal(SIGUSR1, SIG_IGN);
    install(SIGUSR2, 0);
    fflush(stdout);
    pid_t child = fork();
    if (!child) { execl(self, self, "disposition", NULL); _exit(99); }
    int status = reap(child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

/* Scripts "#!" pelo execve. O interpretador é este programa no modo "args", que
 * confere o argv recebido com o esperado (um item por linha em EXPECT). */
static char interpreter[256];
static void write_script(const char *path, const char *line, const char *program)
{
    FILE *file = fopen(path, "w");
    CHECK(file != NULL);
    if (!file) return;
    fprintf(file, line, program);
    CHECK(fclose(file) == 0);
    CHECK(chmod(path, 0755) == 0);
}
static int run_script(const char *path, const char *expect, char *const argv[])
{
    fflush(stdout);
    pid_t child = fork();
    if (!child) {
        setenv("EXPECT", expect, 1);
        execv(path, argv);
        _exit(100 + errno);
    }
    int status = reap(child);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
static int check_args(int argc, char **argv)
{
    char got[2048] = "";
    size_t used = 0;
    for (int i = 1; i < argc; ++i) used += (size_t)snprintf(got + used, sizeof(got) - used, "%s\n", argv[i]);
    const char *expect = getenv("EXPECT");
    if (expect && !strcmp(got, expect)) return 0;
    printf("argv recebido:\n%sesperado:\n%s", got, expect ? expect : "(nada)\n");
    return 1;
}
static void test_script(void)
{
    char *plain[] = { "nome", "um", "dois tres", NULL }, *none[] = { "nome", NULL };
    ssize_t length = readlink("/proc/self/exe", interpreter, sizeof(interpreter) - 1);
    CHECK(length > 0);
    if (length <= 0) return;
    write_script("script-a", "#!%s args\ncorpo\n", interpreter);
    CHECK(run_script("./script-a", "args\n./script-a\num\ndois tres\n", plain) == 0);
    CHECK(run_script("script-a", "args\nscript-a\n", none) == 0);
    /* Espaços em volta, e o resto da linha é um argumento só. */
    write_script("script-b", "#! \t%s  args  b c \t\ncorpo\n", interpreter);
    CHECK(run_script("script-b", "args  b c\nscript-b\num\ndois tres\n", plain) == 0);
    /* Sem argumento e sem fim de linha: o script vira o argv[1]. */
    write_script("args", "#!%s", interpreter);
    CHECK(run_script("args", "args\num\ndois tres\n", plain) == 0);
    /* O interpretador também é um script. */
    write_script("script-c", "#!%s x\n", "script-a");
    CHECK(run_script("script-c", "args\nscript-a\nx\nscript-c\num\ndois tres\n", plain) == 0);
    /* Em /tmp, que no maiOS fica em memória. */
    write_script("/tmp/maios-script", "#!%s args\n", interpreter);
    CHECK(run_script("/tmp/maios-script", "args\n/tmp/maios-script\num\ndois tres\n", plain) == 0);
    /* Erros: o processo que chamou continua vivo e recebe o errno. */
    write_script("script-d", "#!%s\n", "/nao/existe");
    CHECK(run_script("script-d", "", plain) == 100 + ENOENT);
    write_script("script-d", "#!%s\n", "script-d");
    CHECK(run_script("script-d", "", plain) == 100 + ELOOP);
    write_script("script-d", "#!%s\n", "  ");
    CHECK(run_script("script-d", "", plain) == 100 + ENOEXEC);
    write_script("script-d", "%s\n", "echo sem interpretador");
    CHECK(run_script("script-d", "", plain) == 100 + ENOEXEC);
    write_script("script-d", "%s", "");
    CHECK(run_script("script-d", "", plain) == 100 + ENOEXEC);
    char big[400];
    memset(big, 'x', sizeof(big)); big[0] = '/'; big[sizeof(big) - 1] = 0;
    write_script("script-d", "#!%s\n", big);
    CHECK(run_script("script-d", "", plain) == 100 + ENOEXEC);
    static const char *const files[] = { "script-a", "script-b", "script-c", "script-d", "args", "/tmp/maios-script" };
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); ++i) CHECK(unlink(files[i]) == 0);
}

static void on_interrupt(int number) { (void)number; (void)!write(1, "PEGOU\n", 6); }

int main(int argc, char **argv)
{
    self = argv[0];
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "disposition")) {
        struct sigaction one, two;
        sigaction(SIGUSR1, NULL, &one); sigaction(SIGUSR2, NULL, &two);
        return one.sa_handler != SIG_IGN || two.sa_handler != SIG_DFL;
    }
    if (!strncmp(mode, "args", 4)) return check_args(argc, argv);
    if (*mode) printf("PRONTO %s\n", mode);
    if (!strcmp(mode, "spin")) for (;;) __asm__ volatile("");
    if (!strcmp(mode, "sleep")) for (;;) sleep(1000);
    if (!strcmp(mode, "read")) { char line[64]; ssize_t n = read(0, line, sizeof(line)); return n < 0 ? 1 : 0; }
    if (!strcmp(mode, "catch")) { signal(SIGINT, on_interrupt); pause(); puts("SEGUIU"); return 5; }
    if (!strcmp(mode, "thread")) { pthread_t t; pthread_create(&t, NULL, exiter, NULL); for (;;) pause(); }
    if (!strcmp(mode, "job")) return run_job_mode();
    if (!strcmp(mode, "segv")) { *(volatile int *)(uintptr_t)0x1234 = 1; return 0; }
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "basico", test_basic }, { "mascara", test_mask }, { "tempo real", test_realtime },
        { "filhos", test_children }, { "recomeco", test_restart }, { "select", test_select }, { "timers", test_timers },
        { "falhas", test_faults }, { "contexto", test_context }, { "threads", test_threads },
        { "exec", test_exec }, { "scripts", test_script }, { "grupos", test_groups }, { "parada", test_stop },
        { "orfaos", test_orphans }, { "console", test_console }, { "pty", test_pty },
    };
    for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        int before = failures;
        printf("teste %s\n", tests[i].name);
        tests[i].run();
        printf("teste %s: %s\n", tests[i].name, failures == before ? "ok" : "FALHOU");
    }
    printf("SINAIS: %d falhas em %d verificacoes\n", failures, checks);
    return failures != 0;
}
