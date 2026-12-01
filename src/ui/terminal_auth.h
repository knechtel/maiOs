#ifndef MAIOS_TERMINAL_AUTH_H
#define MAIOS_TERMINAL_AUTH_H

#include <stddef.h>

#define TERMINAL_USER_CAPACITY 32
#define TERMINAL_PASSWORD_CAPACITY 129
#define TERMINAL_PASSWORD_MIN 12

/* 1: stored credentials, 0: first boot, -1: unreadable or invalid store. */
int terminal_auth_prepare(void);
int terminal_auth_valid_user(const char *user);
int terminal_auth_create(const char *user, const char *password, size_t length);
const char *terminal_auth_user(void);
int terminal_auth_verify(const char *user, const char *password, size_t length);
void terminal_auth_clear(void *buffer, size_t length);

#endif
