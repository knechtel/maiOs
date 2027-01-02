/* Substitutos do escalonador e do fs lock para testar arquivos do kernel no
 * hospedeiro (cada teste inclui o .c que testa). Uma tarefa só, sem disputa,
 * mas o lock conta a profundidade e chama a gravação adiada como o real. */
#ifndef MAIOS_TEST_KERNEL_STUBS_H
#define MAIOS_TEST_KERNEL_STUBS_H

#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include "fslock.h"
#include "scheduler.h"

int maios_background_ssh_context(void) { return 0; }
int linux_signal_interrupted(void) { return 0; }
unsigned int task_current_id(void) { return 0; }
void task_yield(void) { }

int64_t maios_realtime_offset(void) { return 1700000000; }
uint64_t scheduler_time_ns(void) { return 0; }

static unsigned int critical_sections;
void scheduler_critical_enter(void) { ++critical_sections; }
void scheduler_critical_leave(void) { assert(critical_sections); --critical_sections; }

static unsigned int fs_depth;
static int (*fs_flush)(void);
void fs_lock_set_flush(int (*flush)(void)) { fs_flush = flush; }
void fs_lock_enter(void) { ++fs_depth; }
void fs_lock_leave(void)
{
    assert(fs_depth);
    if (fs_depth == 1 && fs_flush) (void)fs_flush();
    --fs_depth;
}
void fs_lock_pass(void) { }
int fs_lock_waiters(void) { return 0; }
unsigned int fs_lock_owner(void) { return fs_depth ? 0 : FS_LOCK_NO_OWNER; }

#endif
