/* Estado global do sistema, relógio e resumo das CPUs. */
#ifndef MAIOS_SYSTEM_H
#define MAIOS_SYSTEM_H

#include <stdint.h>

/* kernel.c */
extern int disk_ready;
extern int local_session_active;
extern int network_stack_ready;
void print_cpu_summary(void);

/* rtc.c */
void initialize_realtime(void);
void show_date_time(void);
void login_clock(char clock[40], int twelve_hours);

#endif
