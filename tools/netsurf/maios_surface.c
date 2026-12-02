/* maiOS display adapter for the NetSurf framebuffer frontend. */
#include <stdbool.h>
#include <stdlib.h>

#include "libnsfb.h"
#include "libnsfb_event.h"
#include "libnsfb_plot.h"
#include "nsfb.h"
#include "surface.h"
#include "maios_display.h"

extern const nsfb_surface_rtns_t ram_rtns;

static long display_call(long number, uintptr_t argument, uintptr_t timeout)
{
    long result;
    __asm__ volatile("syscall" : "=a"(result)
                     : "a"(number), "D"(argument), "S"(timeout)
                     : "rcx", "r11", "memory");
    return result;
}

static int maios_update(nsfb_t *fb, nsfb_bbox_t *box)
{
    int x0 = box->x0 < 0 ? 0 : box->x0;
    int y0 = box->y0 < 0 ? 0 : box->y0;
    int x1 = box->x1 > fb->width ? fb->width : box->x1;
    int y1 = box->y1 > fb->height ? fb->height : box->y1;
    if (x0 >= x1 || y0 >= y1) return 0;
    struct maios_display_update update = {
        .pixels = (uintptr_t)fb->ptr, .stride = fb->linelen,
        .x = x0, .y = y0, .width = x1 - x0, .height = y1 - y0
    };
    return display_call(MAIOS_SYS_DISPLAY_PRESENT, (uintptr_t)&update, 0);
}

static enum nsfb_key_code_e maios_key(unsigned int key)
{
    switch (key) {
    case '\n': return NSFB_KEY_RETURN;
    case 0x80: return NSFB_KEY_UP;
    case 0x81: return NSFB_KEY_DOWN;
    case 0x82: return NSFB_KEY_LEFT;
    case 0x83: return NSFB_KEY_RIGHT;
    case 0x84: return NSFB_KEY_HOME;
    case 0x85: return NSFB_KEY_END;
    case 0x86: return NSFB_KEY_DELETE;
    case 0x88: return NSFB_KEY_PAGEUP;
    case 0x89: return NSFB_KEY_PAGEDOWN;
    default: return key < 127 ? key : NSFB_KEY_UNKNOWN;
    }
}

static bool maios_input(nsfb_t *fb, nsfb_event_t *event, int timeout)
{
    (void)fb;
    struct maios_display_event input;
    long result = display_call(MAIOS_SYS_DISPLAY_EVENT, (uintptr_t)&input, timeout != 0);
    if (result < 0 || (result == 1 && input.type == MAIOS_DISPLAY_QUIT)) {
        event->type = NSFB_EVENT_CONTROL;
        event->value.controlcode = NSFB_CONTROL_QUIT;
        return true;
    }
    if (!result) return false;
    switch (input.type) {
    case MAIOS_DISPLAY_POINTER:
        event->type = NSFB_EVENT_MOVE_ABSOLUTE;
        event->value.vector.x = input.x;
        event->value.vector.y = input.y;
        event->value.vector.z = 0;
        return true;
    case MAIOS_DISPLAY_BUTTON:
        event->type = input.pressed ? NSFB_EVENT_KEY_DOWN : NSFB_EVENT_KEY_UP;
        event->value.keycode = input.value == 1 ? NSFB_KEY_MOUSE_1 :
                              input.value == 2 ? NSFB_KEY_MOUSE_3 : NSFB_KEY_MOUSE_2;
        return true;
    case MAIOS_DISPLAY_KEY:
        event->type = NSFB_EVENT_KEY_DOWN;
        event->value.keycode = maios_key(input.value);
        return true;
    default:
        return false;
    }
}

static nsfb_surface_rtns_t maios_rtns;

__attribute__((constructor))
static void register_maios_surface(void)
{
    maios_rtns = ram_rtns;
    maios_rtns.update = maios_update;
    maios_rtns.input = maios_input;
    _nsfb_register_surface((enum nsfb_type_e)(NSFB_SURFACE_COUNT + 1), &maios_rtns, "maios");
}
