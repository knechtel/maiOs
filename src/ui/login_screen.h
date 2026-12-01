#ifndef MAIOS_LOGIN_SCREEN_H
#define MAIOS_LOGIN_SCREEN_H

#include <stdint.h>

typedef enum {
    LOGIN_USER, LOGIN_PASSWORD, LOGIN_VISIBILITY, LOGIN_SUBMIT,
    LOGIN_SHUTDOWN, LOGIN_RESTART, LOGIN_SETTINGS, LOGIN_CLOCK_FORMAT,
    LOGIN_CONTROL_COUNT
} login_control_t;

typedef struct {
    const char *user, *password, *status, *clock;
    login_control_t focus;
    int setup, confirm, visible, error, settings, clock_12h, network_link, can_shutdown;
} login_view_t;

enum {
    LOGIN_FORM = 1, LOGIN_HEADER = 2, LOGIN_FOOTER = 4,
    LOGIN_USER_FIELD = 8, LOGIN_PASSWORD_FIELD = 16, LOGIN_SIGN_IN = 32,
    LOGIN_FIELDS = LOGIN_USER_FIELD | LOGIN_PASSWORD_FIELD | LOGIN_SIGN_IN
};

void login_screen_init(uint32_t *framebuffer, unsigned int pitch, int width, int height);
void login_screen_draw(const login_view_t *view, unsigned int regions);
login_control_t login_screen_hit(const login_view_t *view, int x, int y);

#endif
