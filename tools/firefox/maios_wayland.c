#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include "xdg-shell-server-protocol.h"
#include "../../src/linux/maios_display.h"

enum { SURFACE_WIDTH = 640, SURFACE_HEIGHT = 400, MAX_SURFACES = 8, MAX_FRAMES = 16 };
typedef struct { uint32_t events; uint64_t data; } __attribute__((packed)) epoll_abi_event_t;
typedef struct { uint64_t pixels; uint32_t stride, x, y, width, height; } display_update_t;

typedef struct {
    struct wl_resource *resource, *pending_buffer, *buffer;
    struct wl_resource *xdg_surface, *toplevel;
    struct wl_resource *frames[MAX_FRAMES];
    unsigned int frame_count;
    int configured, mapped;
} surface_t;

static struct wl_display *display;
static surface_t surfaces[MAX_SURFACES];
static uint32_t frame[SURFACE_WIDTH * SURFACE_HEIGHT];
static uint32_t serial_number = 1;
static int browser_status;
static pid_t browser_pid = -1;
static struct wl_resource *keyboard_resource, *pointer_resource, *seat_resource;
static struct wl_resource *pointer_focus;
static int pointer_entered;
static uint32_t input_time;
static int quit_requested;

static void keyboard_enter(struct wl_resource *resource, struct wl_resource *surface);

static long maios_call(long number, uintptr_t a1, uintptr_t a2)
{
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(number), "D"(a1), "S"(a2)
                     : "rcx", "r11", "memory");
    return result;
}

static void present_frame(void)
{
    display_update_t update = {
        .pixels = (uintptr_t)frame, .stride = SURFACE_WIDTH * sizeof(uint32_t),
        .width = SURFACE_WIDTH, .height = SURFACE_HEIGHT
    };
    (void)maios_call(MAIOS_SYS_DISPLAY_PRESENT, (uintptr_t)&update, 0);
}

static surface_t *surface_from_resource(struct wl_resource *resource)
{
    return wl_resource_get_user_data(resource);
}

static void surface_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    surface_t *surface = surface_from_resource(resource);
    if (surface) {
        if (surface->buffer) wl_buffer_send_release(surface->buffer);
        if (surface->pending_buffer && surface->pending_buffer != surface->buffer)
            wl_buffer_send_release(surface->pending_buffer);
        *surface = (surface_t){0};
    }
    wl_resource_destroy(resource);
}

static void surface_attach(struct wl_client *client, struct wl_resource *resource,
                           struct wl_resource *buffer, int32_t x, int32_t y)
{
    (void)client; (void)x; (void)y;
    surface_from_resource(resource)->pending_buffer = buffer;
}

static void surface_damage(struct wl_client *client, struct wl_resource *resource,
                           int32_t x, int32_t y, int32_t width, int32_t height)
{
    (void)client; (void)resource; (void)x; (void)y; (void)width; (void)height;
}

static void surface_frame(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    surface_t *surface = surface_from_resource(resource);
    if (surface->frame_count >= MAX_FRAMES) return;
    struct wl_resource *callback = wl_resource_create(client, &wl_callback_interface, 1, id);
    if (callback) surface->frames[surface->frame_count++] = callback;
}

static void surface_region(struct wl_client *client, struct wl_resource *resource,
                           struct wl_resource *region)
{
    (void)client; (void)resource; (void)region;
}

static void surface_integer(struct wl_client *client, struct wl_resource *resource, int32_t value)
{
    (void)client; (void)resource; (void)value;
}

static void surface_offset(struct wl_client *client, struct wl_resource *resource,
                           int32_t x, int32_t y)
{
    (void)client; (void)resource; (void)x; (void)y;
}

static void surface_release_callback(struct wl_client *client, struct wl_resource *resource,
                                     uint32_t id)
{
    (void)client;
    struct wl_resource *callback = wl_resource_create(wl_resource_get_client(resource),
                                                       &wl_callback_interface, 1, id);
    if (callback) {
        wl_callback_send_done(callback, 0);
        wl_resource_destroy(callback);
    }
}

static void surface_commit(struct wl_client *client, struct wl_resource *resource);

static const struct wl_surface_interface surface_impl = {
    .destroy = surface_destroy, .attach = surface_attach, .damage = surface_damage,
    .frame = surface_frame, .set_opaque_region = surface_region,
    .set_input_region = surface_region, .commit = surface_commit,
    .set_buffer_transform = surface_integer, .set_buffer_scale = surface_integer,
    .damage_buffer = surface_damage, .offset = surface_offset,
    .get_release = surface_release_callback
};

static void render_surface(surface_t *surface)
{
    if (!surface->buffer) return;
    struct wl_shm_buffer *shm = wl_shm_buffer_get(surface->buffer);
    if (!shm) return;
    int width = wl_shm_buffer_get_width(shm);
    int height = wl_shm_buffer_get_height(shm);
    int stride = wl_shm_buffer_get_stride(shm);
    uint32_t format = wl_shm_buffer_get_format(shm);
    if (width < 1 || height < 1 || width > 2048 || height > 2048 ||
        stride < width * 4 ||
        (format != WL_SHM_FORMAT_ARGB8888 && format != WL_SHM_FORMAT_XRGB8888)) return;
    uint8_t *pixels = wl_shm_buffer_get_data(shm);
    wl_shm_buffer_begin_access(shm);
    for (int y = 0; y < SURFACE_HEIGHT; ++y) {
        for (int x = 0; x < SURFACE_WIDTH; ++x) {
            uint32_t color = 0x00241c23u;
            if (x < width && y < height) {
                const uint8_t *src = pixels + (size_t)y * (size_t)stride + (size_t)x * 4u;
                uint32_t value = (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
                                 ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
                color = format == WL_SHM_FORMAT_XRGB8888 ? value & 0x00ffffffu : value;
            }
            frame[y * SURFACE_WIDTH + x] = color;
        }
    }
    wl_shm_buffer_end_access(shm);
    present_frame();
    surface->mapped = 1;
    wl_buffer_send_release(surface->buffer);
    for (unsigned int i = 0; i < surface->frame_count; ++i) {
        wl_callback_send_done(surface->frames[i], serial_number);
        wl_resource_destroy(surface->frames[i]);
    }
    surface->frame_count = 0;
}

static void surface_commit(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    surface_t *surface = surface_from_resource(resource);
    int was_mapped = surface->mapped;
    if (surface->pending_buffer != surface->buffer) {
        if (surface->buffer) wl_buffer_send_release(surface->buffer);
        surface->buffer = surface->pending_buffer;
        surface->pending_buffer = NULL;
    }
    if (surface->xdg_surface && !surface->configured) {
        surface->configured = 1;
        uint32_t serial = ++serial_number;
        struct wl_array states;
        wl_array_init(&states);
        xdg_toplevel_send_configure(surface->toplevel, SURFACE_WIDTH, SURFACE_HEIGHT, &states);
        xdg_surface_send_configure(surface->xdg_surface, serial);
        wl_array_release(&states);
    }
    render_surface(surface);
    if (!was_mapped && surface->mapped)
        keyboard_enter(keyboard_resource, surface->resource);
}

static void compositor_create_surface(struct wl_client *client,
                                      struct wl_resource *resource, uint32_t id)
{
    (void)resource;
    surface_t *surface = NULL;
    for (unsigned int i = 0; i < MAX_SURFACES; ++i)
        if (!surfaces[i].resource) { surface = &surfaces[i]; break; }
    if (!surface) { wl_client_post_no_memory(client); return; }
    struct wl_resource *created = wl_resource_create(client, &wl_surface_interface, 4, id);
    if (!created) { wl_client_post_no_memory(client); return; }
    *surface = (surface_t){ .resource = created };
    wl_resource_set_implementation(created, &surface_impl, surface, NULL);
}

static void noop_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client; wl_resource_destroy(resource);
}

static void region_add(struct wl_client *client, struct wl_resource *resource,
                       int32_t x, int32_t y, int32_t width, int32_t height)
{
    (void)client; (void)resource; (void)x; (void)y; (void)width; (void)height;
}

static void compositor_create_region(struct wl_client *client,
                                     struct wl_resource *resource, uint32_t id)
{
    (void)resource;
    struct wl_resource *region = wl_resource_create(client, &wl_region_interface, 1, id);
    static const struct wl_region_interface impl = {
        .destroy = noop_destroy, .add = region_add, .subtract = region_add
    };
    if (region) wl_resource_set_implementation(region, &impl, NULL, NULL);
}

static const struct wl_compositor_interface compositor_impl = {
    .create_surface = compositor_create_surface,
    .create_region = compositor_create_region,
    .release = noop_destroy
};

static char *make_keymap(size_t *size)
{
    struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!context) return NULL;
    const struct xkb_rule_names rules = {
        .rules = "evdev", .model = "pc105", .layout = "us"
    };
    struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, &rules,
                                                           XKB_KEYMAP_COMPILE_NO_FLAGS);
    xkb_context_unref(context);
    if (!keymap) return NULL;
    char *text = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    xkb_keymap_unref(keymap);
    if (text) *size = strlen(text) + 1;
    return text;
}

static void keyboard_enter(struct wl_resource *resource, struct wl_resource *surface)
{
    if (!resource || !surface) return;
    struct wl_array keys;
    wl_array_init(&keys);
    wl_keyboard_send_enter(resource, ++serial_number, surface, &keys);
    wl_keyboard_send_modifiers(resource, serial_number, 0, 0, 0, 0);
    wl_array_release(&keys);
}

static void keyboard_release(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    if (keyboard_resource == resource) keyboard_resource = NULL;
    wl_resource_destroy(resource);
}

static const struct wl_keyboard_interface keyboard_impl = { .release = keyboard_release };

static void seat_get_keyboard(struct wl_client *client, struct wl_resource *seat, uint32_t id)
{
    (void)seat;
    struct wl_resource *resource = wl_resource_create(client, &wl_keyboard_interface, 4, id);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &keyboard_impl, NULL, NULL);
    keyboard_resource = resource;
    size_t size = 0;
    char *text = make_keymap(&size);
    if (text) {
        const char name[] = "maiOS-xkb-keymap";
        int fd = (int)maios_call(319, (uintptr_t)name, 1);
        if (fd >= 0 && maios_call(77, (uintptr_t)fd, size) == 0 &&
            write(fd, text, size) == (ssize_t)size) {
            wl_keyboard_send_keymap(resource, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                                    fd, (uint32_t)size);
            (void)maios_call(3, (uintptr_t)fd, 0);
        } else {
            if (fd >= 0) (void)maios_call(3, (uintptr_t)fd, 0);
            wl_keyboard_send_keymap(resource, WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP, -1, 0);
        }
        free(text);
    } else {
        wl_keyboard_send_keymap(resource, WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP, -1, 0);
    }
    for (unsigned int i = 0; i < MAX_SURFACES; ++i)
        if (surfaces[i].mapped) { keyboard_enter(resource, surfaces[i].resource); break; }
}

static void seat_get_pointer(struct wl_client *client, struct wl_resource *seat, uint32_t id);
static void seat_get_touch(struct wl_client *client, struct wl_resource *seat, uint32_t id)
{
    (void)client; (void)id;
    wl_resource_post_error(seat, WL_SEAT_ERROR_MISSING_CAPABILITY, "touch is not available");
}
static void seat_release(struct wl_client *client, struct wl_resource *resource)
{ (void)client; if (seat_resource == resource) seat_resource = NULL; wl_resource_destroy(resource); }
static const struct wl_seat_interface seat_impl = {
    .get_pointer = seat_get_pointer, .get_keyboard = seat_get_keyboard,
    .get_touch = seat_get_touch, .release = seat_release
};

static void data_source_offer(struct wl_client *client, struct wl_resource *resource,
                              const char *mime_type)
{ (void)client; (void)resource; (void)mime_type; }
static void data_source_destroy(struct wl_client *client, struct wl_resource *resource)
{ (void)client; wl_resource_destroy(resource); }
static void data_source_actions(struct wl_client *client, struct wl_resource *resource,
                                uint32_t actions)
{ (void)client; (void)resource; (void)actions; }
static const struct wl_data_source_interface data_source_impl = {
    .offer = data_source_offer, .destroy = data_source_destroy,
    .set_actions = data_source_actions
};

static void data_device_start_drag(struct wl_client *client, struct wl_resource *resource,
                                   struct wl_resource *source, struct wl_resource *origin,
                                   struct wl_resource *icon, uint32_t serial)
{ (void)client; (void)resource; (void)source; (void)origin; (void)icon; (void)serial; }
static void data_device_set_selection(struct wl_client *client, struct wl_resource *resource,
                                      struct wl_resource *source, uint32_t serial)
{ (void)client; (void)resource; (void)source; (void)serial; }
static void data_device_release(struct wl_client *client, struct wl_resource *resource)
{ (void)client; wl_resource_destroy(resource); }
static const struct wl_data_device_interface data_device_impl = {
    .start_drag = data_device_start_drag, .set_selection = data_device_set_selection,
    .release = data_device_release
};

static void data_manager_create_source(struct wl_client *client,
                                       struct wl_resource *resource, uint32_t id)
{
    struct wl_resource *source = wl_resource_create(client, &wl_data_source_interface,
                                                     wl_resource_get_version(resource), id);
    if (!source) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(source, &data_source_impl, NULL, NULL);
}
static void data_manager_get_device(struct wl_client *client,
                                    struct wl_resource *resource, uint32_t id,
                                    struct wl_resource *seat)
{
    (void)resource;
    if (!seat) { wl_client_post_no_memory(client); return; }
    struct wl_resource *device = wl_resource_create(client, &wl_data_device_interface, 1, id);
    if (!device) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(device, &data_device_impl, NULL, NULL);
}
static void data_manager_release(struct wl_client *client, struct wl_resource *resource)
{ (void)client; wl_resource_destroy(resource); }
static const struct wl_data_device_manager_interface data_manager_impl = {
    .create_data_source = data_manager_create_source,
    .get_data_device = data_manager_get_device,
    .release = data_manager_release
};
static void bind_data_manager(struct wl_client *client, void *data,
                              uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client,
        &wl_data_device_manager_interface, version > 4 ? 4 : version, id);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &data_manager_impl, NULL, NULL);
}

static void bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &wl_seat_interface,
                                                       version > 7 ? 7 : version, id);
    if (!resource) return;
    seat_resource = resource;
    wl_resource_set_implementation(resource, &seat_impl, NULL, NULL);
    wl_seat_send_capabilities(resource, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (wl_resource_get_version(resource) >= 2) wl_seat_send_name(resource, "maiOS seat");
}

static void pointer_set_cursor(struct wl_client *client, struct wl_resource *resource,
                               uint32_t serial, struct wl_resource *surface,
                               int32_t x, int32_t y)
{ (void)client; (void)resource; (void)serial; (void)surface; (void)x; (void)y; }
static void pointer_release(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    if (pointer_resource == resource) pointer_resource = NULL;
    wl_resource_destroy(resource);
}
static const struct wl_pointer_interface pointer_impl = {
    .set_cursor = pointer_set_cursor, .release = pointer_release
};
static void seat_get_pointer(struct wl_client *client, struct wl_resource *seat, uint32_t id)
{
    (void)seat;
    struct wl_resource *resource = wl_resource_create(client, &wl_pointer_interface, 5, id);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &pointer_impl, NULL, NULL);
    pointer_resource = resource;
}

static void deliver_key(uint32_t key, uint32_t state)
{
    if (!keyboard_resource) return;
    wl_keyboard_send_key(keyboard_resource, ++serial_number, input_time, key, state);
}

static void deliver_key_with_shift(uint32_t key, int shift)
{
    if (!keyboard_resource) return;
    if (shift) {
        deliver_key(42, WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_keyboard_send_modifiers(keyboard_resource, ++serial_number, 1, 0, 0, 0);
    }
    deliver_key(key, WL_KEYBOARD_KEY_STATE_PRESSED);
    deliver_key(key, WL_KEYBOARD_KEY_STATE_RELEASED);
    if (shift) {
        deliver_key(42, WL_KEYBOARD_KEY_STATE_RELEASED);
        wl_keyboard_send_modifiers(keyboard_resource, ++serial_number, 0, 0, 0, 0);
    }
}

static void deliver_character(uint32_t character)
{
    static const uint8_t letter_codes[26] = {
        30,48,46,32,18,33,34,35,23,36,37,38,50,49,24,25,16,19,31,20,22,47,17,45,21,44
    };
    if (character >= 'a' && character <= 'z') { deliver_key_with_shift(letter_codes[character-'a'], 0); return; }
    if (character >= 'A' && character <= 'Z') { deliver_key_with_shift(letter_codes[character-'A'], 1); return; }
    if (character >= '1' && character <= '9') { deliver_key_with_shift(2u + character-'1', 0); return; }
    if (character == '0') { deliver_key_with_shift(11, 0); return; }
    switch (character) {
    case ' ': deliver_key_with_shift(57, 0); break;
    case '\n': case '\r': deliver_key_with_shift(28, 0); break;
    case '\b': case 0x7f: deliver_key_with_shift(14, 0); break;
    case '\t': deliver_key_with_shift(15, 0); break;
    case '-': deliver_key_with_shift(12, 0); break;
    case '_': deliver_key_with_shift(12, 1); break;
    case '=': deliver_key_with_shift(13, 0); break;
    case '+': deliver_key_with_shift(13, 1); break;
    case '[': deliver_key_with_shift(26, 0); break;
    case '{': deliver_key_with_shift(26, 1); break;
    case ']': deliver_key_with_shift(27, 0); break;
    case '}': deliver_key_with_shift(27, 1); break;
    case ';': deliver_key_with_shift(39, 0); break;
    case ':': deliver_key_with_shift(39, 1); break;
    case '\'': deliver_key_with_shift(40, 0); break;
    case '"': deliver_key_with_shift(40, 1); break;
    case '`': deliver_key_with_shift(41, 0); break;
    case '~': deliver_key_with_shift(41, 1); break;
    case '\\': deliver_key_with_shift(43, 0); break;
    case '|': deliver_key_with_shift(43, 1); break;
    case ',': deliver_key_with_shift(51, 0); break;
    case '<': deliver_key_with_shift(51, 1); break;
    case '.': deliver_key_with_shift(52, 0); break;
    case '>': deliver_key_with_shift(52, 1); break;
    case '/': deliver_key_with_shift(53, 0); break;
    case '?': deliver_key_with_shift(53, 1); break;
    case '!': deliver_key_with_shift(2, 1); break;
    case '@': deliver_key_with_shift(3, 1); break;
    case '#': deliver_key_with_shift(4, 1); break;
    case '$': deliver_key_with_shift(5, 1); break;
    case '%': deliver_key_with_shift(6, 1); break;
    case '^': deliver_key_with_shift(7, 1); break;
    case '&': deliver_key_with_shift(8, 1); break;
    case '*': deliver_key_with_shift(9, 1); break;
    case '(': deliver_key_with_shift(10, 1); break;
    case ')': deliver_key_with_shift(11, 1); break;
    }
}

static void deliver_pointer(const struct maios_display_event *input)
{
    if (!pointer_resource) return;
    surface_t *surface = NULL;
    for (unsigned int i = 0; i < MAX_SURFACES; ++i)
        if (surfaces[i].mapped) { surface = &surfaces[i]; break; }
    if (!surface) return;
    if (input->type == MAIOS_DISPLAY_POINTER) {
        wl_fixed_t x = wl_fixed_from_int(input->x), y = wl_fixed_from_int(input->y);
        if (!pointer_entered || pointer_focus != surface->resource) {
            if (pointer_entered && pointer_focus)
                wl_pointer_send_leave(pointer_resource, ++serial_number, pointer_focus);
            wl_pointer_send_enter(pointer_resource, ++serial_number, surface->resource, x, y);
            pointer_focus = surface->resource;
            pointer_entered = 1;
        } else wl_pointer_send_motion(pointer_resource, input_time, x, y);
        if (wl_resource_get_version(pointer_resource) >= 5) wl_pointer_send_frame(pointer_resource);
    } else if (input->type == MAIOS_DISPLAY_BUTTON && pointer_entered) {
        uint32_t button = input->value == 1 ? 0x110u : input->value == 2 ? 0x111u : 0x112u;
        wl_pointer_send_button(pointer_resource, ++serial_number, input_time, button,
            input->pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
        if (wl_resource_get_version(pointer_resource) >= 5) wl_pointer_send_frame(pointer_resource);
    }
}

static void dispatch_input(void)
{
    struct maios_display_event input = {0};
    if (maios_call(MAIOS_SYS_DISPLAY_EVENT, (uintptr_t)&input, 0) != 1) return;
    ++input_time;
    if (input.type == MAIOS_DISPLAY_QUIT) {
        quit_requested = 1;
    } else if (input.type == MAIOS_DISPLAY_KEY) {
        if (input.value == 0x80) deliver_key_with_shift(103, 0);
        else if (input.value == 0x81) deliver_key_with_shift(108, 0);
        else if (input.value == 0x82) deliver_key_with_shift(105, 0);
        else if (input.value == 0x83) deliver_key_with_shift(106, 0);
        else deliver_character(input.value);
    } else if (input.type == MAIOS_DISPLAY_POINTER || input.type == MAIOS_DISPLAY_BUTTON)
        deliver_pointer(&input);
}

static void bind_compositor(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &wl_compositor_interface,
                                                       version > 4 ? 4 : version, id);
    if (resource) wl_resource_set_implementation(resource, &compositor_impl, NULL, NULL);
}

static void xdg_wm_destroy(struct wl_client *client, struct wl_resource *resource)
{ (void)client; wl_resource_destroy(resource); }

static void xdg_positioner_create(struct wl_client *client, struct wl_resource *resource,
                                  uint32_t id)
{
    (void)resource;
    struct wl_resource *positioner = wl_resource_create(client, &xdg_positioner_interface, 1, id);
    if (positioner) wl_resource_set_implementation(positioner, NULL, NULL, NULL);
}

static void xdg_get_surface(struct wl_client *client, struct wl_resource *resource,
                            uint32_t id, struct wl_resource *wl_surface)
{
    (void)resource;
    surface_t *surface = surface_from_resource(wl_surface);
    if (!surface) return;
    struct wl_resource *xdg = wl_resource_create(client, &xdg_surface_interface, 1, id);
    if (!xdg) { wl_client_post_no_memory(client); return; }
    surface->xdg_surface = xdg;
    wl_resource_set_user_data(xdg, surface);
    extern const struct xdg_surface_interface maios_xdg_surface_impl;
    wl_resource_set_implementation(xdg, &maios_xdg_surface_impl, surface, NULL);
}

static void xdg_pong(struct wl_client *client, struct wl_resource *resource, uint32_t serial)
{ (void)client; (void)resource; (void)serial; }

static const struct xdg_wm_base_interface xdg_wm_impl = {
    .destroy = xdg_wm_destroy, .create_positioner = xdg_positioner_create,
    .get_xdg_surface = xdg_get_surface, .pong = xdg_pong
};

static void xdg_surface_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    surface_t *surface = wl_resource_get_user_data(resource);
    if (surface) surface->xdg_surface = NULL;
    wl_resource_destroy(resource);
}

static void xdg_get_toplevel(struct wl_client *client, struct wl_resource *resource, uint32_t id);
static void xdg_get_popup(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                          struct wl_resource *parent, struct wl_resource *positioner)
{
    (void)client; (void)id; (void)parent; (void)positioner;
    wl_resource_post_error(resource, XDG_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT,
                           "maiOS compositor does not implement popups yet");
}
static void xdg_set_geometry(struct wl_client *client, struct wl_resource *resource,
                             int32_t x, int32_t y, int32_t width, int32_t height)
{ (void)client; (void)resource; (void)x; (void)y; (void)width; (void)height; }
static void xdg_ack(struct wl_client *client, struct wl_resource *resource, uint32_t serial)
{ (void)client; (void)resource; (void)serial; }

const struct xdg_surface_interface maios_xdg_surface_impl = {
    .destroy = xdg_surface_destroy, .get_toplevel = xdg_get_toplevel,
    .get_popup = xdg_get_popup, .set_window_geometry = xdg_set_geometry,
    .ack_configure = xdg_ack
};

static void toplevel_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    surface_t *surface = wl_resource_get_user_data(resource);
    if (surface) surface->toplevel = NULL;
    wl_resource_destroy(resource);
}
static void toplevel_parent(struct wl_client *c, struct wl_resource *r, struct wl_resource *p)
{ (void)c; (void)r; (void)p; }
static void toplevel_string(struct wl_client *c, struct wl_resource *r, const char *s)
{ (void)c; (void)r; (void)s; }
static void toplevel_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                          uint32_t serial, int32_t x, int32_t y)
{ (void)c; (void)r; (void)seat; (void)serial; (void)x; (void)y; }
static void toplevel_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                          uint32_t serial)
{ (void)c; (void)r; (void)seat; (void)serial; }
static void toplevel_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                            uint32_t serial, uint32_t edges)
{ (void)c; (void)r; (void)seat; (void)serial; (void)edges; }
static void toplevel_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{ (void)c; (void)r; (void)w; (void)h; }
static void toplevel_state(struct wl_client *c, struct wl_resource *r)
{ (void)c; (void)r; }
static void toplevel_fullscreen(struct wl_client *c, struct wl_resource *r, struct wl_resource *o)
{ (void)c; (void)r; (void)o; }

static const struct xdg_toplevel_interface toplevel_impl = {
    .destroy = toplevel_destroy, .set_parent = toplevel_parent,
    .set_title = toplevel_string, .set_app_id = toplevel_string,
    .show_window_menu = toplevel_menu, .move = toplevel_move,
    .resize = toplevel_resize, .set_max_size = toplevel_size,
    .set_min_size = toplevel_size, .set_maximized = toplevel_state,
    .unset_maximized = toplevel_state, .set_fullscreen = toplevel_fullscreen,
    .unset_fullscreen = toplevel_state, .set_minimized = toplevel_state
};

static void xdg_get_toplevel(struct wl_client *client, struct wl_resource *resource, uint32_t id)
{
    surface_t *surface = wl_resource_get_user_data(resource);
    struct wl_resource *toplevel = wl_resource_create(client, &xdg_toplevel_interface, 1, id);
    if (!toplevel) { wl_client_post_no_memory(client); return; }
    surface->toplevel = toplevel;
    wl_resource_set_implementation(toplevel, &toplevel_impl, surface, NULL);
}

static void output_release(struct wl_client *client, struct wl_resource *resource)
{ (void)client; wl_resource_destroy(resource); }
static const struct wl_output_interface output_impl = { .release = output_release };

static void bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &wl_output_interface,
                                                       version > 2 ? 2 : version, id);
    if (!resource) return;
    wl_resource_set_implementation(resource, &output_impl, NULL, NULL);
    wl_output_send_geometry(resource, 0, 0, 340, 210, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "maiOS", "Framebuffer", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        SURFACE_WIDTH, SURFACE_HEIGHT, 60000);
    wl_output_send_done(resource);
    wl_output_send_scale(resource, 1);
}

static void bind_xdg_wm(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &xdg_wm_base_interface,
                                                       version > 1 ? 1 : version, id);
    if (resource) wl_resource_set_implementation(resource, &xdg_wm_impl, NULL, NULL);
}

int main(int argc, char **argv)
{
    const char *browser = argc > 1 ? argv[1] : "/apps/firefox/firefox-bin";
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    setenv("WAYLAND_DISPLAY", "wayland-0", 1);
    setenv("HOME", "/tmp", 1);
    display = wl_display_create();
    if (!display) return 2;
    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    if (!wl_global_create(display, &wl_compositor_interface, 4, NULL, bind_compositor) ||
        !wl_global_create(display, &wl_data_device_manager_interface, 4, NULL, bind_data_manager) ||
        !wl_global_create(display, &wl_seat_interface, 7, NULL, bind_seat) ||
        !wl_global_create(display, &wl_output_interface, 2, NULL, bind_output) ||
        !wl_global_create(display, &xdg_wm_base_interface, 1, NULL, bind_xdg_wm) ||
        wl_display_init_shm(display) < 0) return 3;
    if (wl_display_add_socket(display, "wayland-0") < 0) {
        fprintf(stderr, "maiOS Wayland: could not create /tmp/wayland-0 socket\n");
        return 4;
    }
    setenv("GDK_BACKEND", "wayland", 1);
    setenv("MOZ_ENABLE_WAYLAND", "1", 1);
    setenv("MOZ_DISABLE_WAYLAND_PROXY", "1", 1);
    setenv("DBUS_SESSION_BUS_ADDRESS", "disabled:", 1);
    setenv("DBUS_SYSTEM_BUS_ADDRESS", "disabled:", 1);
    setenv("MOZ_DBUS_REMOTE", "0", 1);
    setenv("GTK_USE_PORTAL", "0", 1);
    setenv("GIO_USE_PORTALS", "0", 1);
    setenv("GIO_USE_VFS", "local", 1);
    setenv("GSETTINGS_BACKEND", "memory", 1);
    setenv("NO_AT_BRIDGE", "1", 1);
    setenv("GTK_A11Y", "none", 1);
    setenv("XKB_CONFIG_ROOT", "/apps/firefox/xkb", 1);
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    setenv("LD_LIBRARY_PATH", "/apps/firefox/lib:/apps/firefox", 1);

    const char profile[] = "/tmp/firefox-profile";
    const char profile_lock[] = "/tmp/firefox-profile/parent.lock";
    const char profile_parent_lock[] = "/tmp/firefox-profile/.parentlock";
    const char profile_legacy_lock[] = "/tmp/firefox-profile/lock";
    (void)maios_call(83, (uintptr_t)profile, 0700); /* mkdir; EEXIST is fine */
    (void)maios_call(87, (uintptr_t)profile_lock, 0);
    (void)maios_call(87, (uintptr_t)profile_parent_lock, 0);
    (void)maios_call(87, (uintptr_t)profile_legacy_lock, 0);

    browser_pid = fork();
    if (browser_pid < 0) return 5;
    if (browser_pid == 0) {
        char *const args[] = { (char *)browser, (char *)"--new-instance",
                               (char *)"--no-remote", (char *)"--profile",
                               (char *)profile, (char *)"--new-window",
                               (char *)"https://www.google.com/search?q=Firefox+maiOS", NULL };
        execv(browser, args);
        fprintf(stderr, "maiOS Wayland: exec of Firefox failed, errno=%d\n", errno);
        _exit(127);
    }
    while (waitpid(browser_pid, &browser_status, WNOHANG) == 0) {
        (void)wl_event_loop_dispatch(loop, 15);
        wl_display_flush_clients(display);
        dispatch_input();
        if (quit_requested) break;
    }
    if (WIFEXITED(browser_status))
        fprintf(stderr, "maiOS Wayland: Firefox exited with status %d\n",
                WEXITSTATUS(browser_status));
    else if (WIFSIGNALED(browser_status))
        fprintf(stderr, "maiOS Wayland: Firefox terminated by signal %d\n",
                WTERMSIG(browser_status));
    wl_display_destroy_clients(display);
    wl_display_destroy(display);
    return 0;
}
