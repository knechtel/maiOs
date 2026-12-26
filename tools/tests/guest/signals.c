/* Sinais no maiOS: roda DENTRO do sistema (ver tools/tests/guest_test.py), e
 * também no Linux, que serve de referência para o comportamento esperado.
 * Sem argumentos roda todos os testes; "spin", "sleep", "read", "catch" e
 * "thread" são os modos usados para testar Ctrl+C e a morte do processo raiz. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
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
    if (*mode) printf("PRONTO %s\n", mode);
    if (!strcmp(mode, "spin")) for (;;) __asm__ volatile("");
    if (!strcmp(mode, "sleep")) for (;;) sleep(1000);
    if (!strcmp(mode, "read")) { char line[64]; ssize_t n = read(0, line, sizeof(line)); return n < 0 ? 1 : 0; }
    if (!strcmp(mode, "catch")) { signal(SIGINT, on_interrupt); pause(); puts("SEGUIU"); return 5; }
    if (!strcmp(mode, "thread")) { pthread_t t; pthread_create(&t, NULL, exiter, NULL); for (;;) pause(); }
    if (!strcmp(mode, "segv")) { *(volatile int *)(uintptr_t)0x1234 = 1; return 0; }
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "basico", test_basic }, { "mascara", test_mask }, { "tempo real", test_realtime },
        { "filhos", test_children }, { "recomeco", test_restart }, { "select", test_select }, { "timers", test_timers },
        { "falhas", test_faults }, { "contexto", test_context }, { "threads", test_threads },
        { "exec", test_exec },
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
