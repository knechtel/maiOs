#ifndef MAIOS_DISPLAY_H
#define MAIOS_DISPLAY_H

#include <stdint.h>

#define MAIOS_SYS_DISPLAY_PRESENT 0x10002
#define MAIOS_SYS_DISPLAY_EVENT 0x10003
#define MAIOS_SYS_RESOLVE_IPV4 0x10004

#define MAIOS_FIREFOX_WIDTH 960
#define MAIOS_FIREFOX_HEIGHT 680

enum {
    MAIOS_DISPLAY_POINTER = 1,
    MAIOS_DISPLAY_BUTTON,
    MAIOS_DISPLAY_KEY,
    MAIOS_DISPLAY_QUIT
};

struct maios_display_update {
    uint64_t pixels;
    uint32_t stride;
    uint32_t x, y, width, height;
};

struct maios_display_event {
    uint32_t type;
    int32_t x, y;
    uint32_t value;
    uint32_t pressed;
};

#endif
