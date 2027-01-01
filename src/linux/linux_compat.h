#ifndef MAIOS_LINUX_COMPAT_H
#define MAIOS_LINUX_COMPAT_H

/* maiOs extensions used by the built-in SSH shell. */
#define MAIOS_SYS_DJANGO_RUNSERVER 0x10000
#define MAIOS_SYS_DJANGO_STOP 0x10001

/* uname, /proc/version e /proc/sys/kernel. */
#define LINUX_RELEASE "6.6.0-maios"
#define LINUX_VERSION "#1 maiOS 0.1"
#define LINUX_HOSTNAME "maiOS"
#define LINUX_LAST_CAPABILITY 40u
#define LINUX_ALL_CAPABILITIES ((2ull << LINUX_LAST_CAPABILITY) - 1u)

#include <stddef.h>
#include <stdint.h>

void linux_compat_init(void);
int64_t linux_syscall_dispatch(uint64_t *saved_registers);
/* MSRs de syscall da CPU atual (BSP via linux_compat_init, APs no boot). */
void linux_compat_cpu_init(void);
int linux_enter_user(uint64_t entry, uint64_t user_stack, uint64_t kernel_stack);
void linux_set_kernel_stack(uint64_t stack_top);
void linux_set_program_break(uint64_t address);
void linux_process_reset(void);
void linux_process_set_address_space(uint64_t address_space);
void linux_process_exec_stop_threads(void);
void linux_exec_set_state(uint64_t user_stack);
/* Chamados por boot.s ao voltar ao modo usuário: quadro de interrupção (15
 * registradores + iretq) e o estado de FPU salvo com fxsave. */
void linux_user_exception(uint64_t *frame, uint8_t *fpu);
void linux_interrupt_signals(uint64_t *frame, uint8_t *fpu);
/* Lê o teclado para o terminal dos programas Linux e transforma Ctrl+C,
 * Ctrl+\ e Ctrl+Z em sinais. Em seção crítica ou numa syscall. */
void linux_tty_poll(void);
/* Ctrl+C para o grupo em primeiro plano, sem passar pelo teclado. */
void linux_tty_interrupt(void);
/* Fills buffer with random bytes: RDRAND when the CPU has it, otherwise a
 * TSC-seeded generator (not cryptographic, but never fails). */
void linux_random_bytes(uint8_t *buffer, size_t length);
/* Prints "maiOS: limite atingido: <what>" a few times per call site, so a
 * resource exhausted by a big program (Firefox) is visible in the log. */
void linux_report_limit(const char *what, unsigned int *reported);
void linux_report_kernel_exception(uint64_t vector, uint64_t error, uint64_t rip, uint64_t address);

#endif
