#ifndef MAIOS_SCHEDULER_H
#define MAIOS_SCHEDULER_H

#include <stdint.h>

#define MAIOS_TASK_LIMIT 192u
/* Frequência do tick do escalonador (scheduler_ticks() conta nesta taxa). */
#define SCHEDULER_HZ 100u

typedef void (*task_entry_t)(void *argument);

/* Cria uma tarefa de kernel. Retorna seu identificador ou -1 se a tabela lotou. */
int task_create(task_entry_t entry, void *argument);
/* Cria a tarefa na vaga `slot`, já escolhida por quem chama (a área de syscall e
 * a pilha passadas são as dela). Procurar aqui de novo podia dar outra vaga: a de
 * uma tarefa que terminou fica livre a qualquer momento, sem o kernel lock. */
int task_create_linux_user(unsigned int slot, const uint64_t registers[15], uint64_t rip,
                           uint64_t rsp, uint64_t rflags,
                           uint64_t fs_base, uint64_t gs_base,
                           uint64_t kernel_gs_base, uint64_t kernel_stack_top,
                           uint64_t address_space);
unsigned int task_current_id(void);
unsigned int task_linux_files_group(unsigned int task);
void task_linux_files_clone(unsigned int parent, unsigned int child, int share);
int task_linux_files_exit(unsigned int task, unsigned int *group);
void task_linux_files_reset(void);
void task_set_current_kernel_stack(uint64_t top);
void task_set_current_address_space(uint64_t address_space);
void task_set_current_cpu_context(uint64_t fs_base, uint64_t gs_base,
                                  uint64_t kernel_gs_base);
int task_slot_available(unsigned int id);
/* Um slot retido não recebe threads nem processos Linux novos: o pid seria o
 * número de um grupo de processos que ainda existe. */
void task_hold_slot(unsigned int id, int held);
int task_is_linux_user(void);
void task_block_on(uint64_t key);
int task_block_on_if_unchanged(uint64_t key, volatile uint64_t *generation,
                               uint64_t observed_generation);
/* 1: acordada por task_wake_key; -1: prazo vencido; 2: retomada espúria;
 * 0: o valor já era outro. */
int task_block_on_if_u32_unchanged(uint64_t key, volatile uint32_t *value,
                                   uint32_t expected_value, uint64_t deadline);
unsigned int task_wake_key(uint64_t key, unsigned int maximum);
/* Marca as próximas esperas da tarefa atual como interrompíveis por sinal.
 * Quem marca confere linux_signal_interrupted() antes de dormir e ao acordar,
 * e desmarca em seguida: esperas do disco e de locks não podem ser cortadas. */
void task_set_interruptible(int interruptible);
/* Um sinal chegou para a tarefa: acorda-a de uma espera interrompível ou, se
 * ela roda em outra CPU, faz essa CPU passar já pelo escalonador. */
void task_interrupt(unsigned int id);
void task_mark_exited(unsigned int id, int waitable);
void task_reap(unsigned int id);
void task_kill_linux_threads(void);
void task_yield(void);
/* Se a tarefa atual foi encerrada por outra (ex.: exit_group numa outra CPU
 * enquanto esta esperava o kernel lock), sai dela e não volta. */
void task_exit_if_killed(void);
/* Uso do stub de interrupção (boot.s) após trocar de pilha. */
void scheduler_switch_finish(void);
void task_sleep_one_tick(void);
unsigned int task_count(void);
uint64_t scheduler_ticks(void);
/* Nanossegundos desde o início do escalonador (TSC; mesma base dos ticks). */
uint64_t scheduler_time_ns(void);
/* Ticks de CPU gastos por cada processo Linux (índice pid - 1). */
extern uint32_t process_cpu_ticks[MAIOS_TASK_LIMIT];
extern uint32_t linux_process_pids[MAIOS_TASK_LIMIT];
extern uint32_t task_cpu_ticks[MAIOS_TASK_LIMIT]; /* idem, por tarefa */
/* 'R' se a tarefa roda ou está pronta, 'S' se espera algo, 0 se não existe. */
char task_run_state(unsigned int id);
uint64_t task_address_space(unsigned int id);
uint64_t scheduler_tsc_hz(void); /* 0: TSC não calibrado */
uint64_t *scheduler_tick(uint64_t *saved_stack, uint64_t hardware_irq);
void scheduler_init(void);
/* Carrega a IDT do kernel na CPU atual (BSP ou AP). */
void scheduler_load_idt(void);
/* A tarefa atual pode bloquear (há tarefa e o relógio do escalonador anda)?
 * Numa seção crítica, quem precisa esperar outra tarefa a suspende antes
 * (senão task_yield() não troca de tarefa) e a retoma depois. */
int scheduler_can_block(void);
/* Evento de E/S: produtores (pipes, sockets, eventfd, rede) chamam
 * io_event_signal() quando algo pode ter ficado pronto; quem espera lê
 * io_event_generation() antes de conferir e chama io_event_wait() com esse
 * valor e um prazo (em ticks) se nada estava pronto. */
uint32_t io_event_generation(void);
void io_event_signal(void);
/* 1 = acordou por evento, -1 = prazo, 0 = o evento já tinha acontecido. */
int io_event_wait(uint32_t seen, uint64_t deadline);
/* Esperas encerradas por evento e por prazo (comando about). */
void io_event_stats(uint64_t *woken, uint64_t *timed_out);
uint64_t scheduler_critical_suspend(void);
void scheduler_critical_resume(uint64_t saved);
void scheduler_critical_enter(void);
void scheduler_critical_leave(void);

#endif
