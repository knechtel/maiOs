#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-server-protocol.h"
#include "../../src/linux/maios_display.h"

enum { SURFACE_WIDTH = MAIOS_FIREFOX_WIDTH, SURFACE_HEIGHT = MAIOS_FIREFOX_HEIGHT, MAX_SURFACES = 128, MAX_FRAMES = 16 };
typedef struct { uint32_t events; uint64_t data; } __attribute__((packed)) epoll_abi_event_t;
typedef struct { uint64_t pixels; uint32_t stride, x, y, width, height; } display_update_t;

typedef struct surface {
    struct wl_resource *resource, *pending_buffer, *subsurface;
    struct wl_resource *xdg_surface, *toplevel;
    struct wl_listener buffer_destroy;
    struct wl_list children, sibling;
    struct surface *parent;
    struct wl_resource *frames[MAX_FRAMES];
    unsigned int frame_count;
    uint64_t map_order;
    int configured, mapped, attached, synchronized, above_parent;
    int width, height;
    int32_t x, y, pending_x, pending_y;
    uint32_t *pixels; /* SURFACE_WIDTH x SURFACE_HEIGHT copy, allocated on first buffer */
    struct wl_resource *popup;  /* xdg_popup role: drawn above its parent */
    int32_t geometry_x, geometry_y; /* xdg_surface window geometry origin */
    int32_t popup_x, popup_y, popup_width, popup_height; /* parent-geometry relative */
} surface_t;

typedef struct {
    int32_t width, height;
    int32_t anchor_x, anchor_y, anchor_width, anchor_height;
    uint32_t anchor, gravity, constraint;
    int32_t offset_x, offset_y;
} positioner_t;

/* Cursor surface chosen by the client with wl_pointer.set_cursor. */
static struct wl_resource *cursor_surface;
static int32_t cursor_hotspot_x, cursor_hotspot_y;
static void send_cursor(surface_t *surface);

static struct wl_display *display;
static surface_t surfaces[MAX_SURFACES];
static uint32_t frame[SURFACE_WIDTH * SURFACE_HEIGHT];
static uint32_t serial_number = 1;
static int browser_status;
static pid_t browser_pid = -1;
static unsigned int startup_surface_count, startup_commit_count;
static int first_frame_presented;
struct input_binding {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_resource *focus;
};

static struct wl_resource *seat_resource;
static struct wl_list keyboards, pointers;
static struct wl_resource *keyboard_focus;
static uint64_t next_map_order;
static uint32_t input_time;
static int quit_requested;
static unsigned int protocol_trace_count;
static unsigned int dispatch_trace_count;
static unsigned int client_trace_count;
static int wayland_client_seen;
static struct wl_listener client_created_listener;

static void trace_client_created(struct wl_listener *listener, void *data)
{
    (void)listener;
    (void)data;
    wayland_client_seen = 1;
    if (client_trace_count++ < 8)
        fprintf(stderr, "maiOS Wayland: cliente Wayland registrado\n");
}

static void trace_wayland_protocol(void *data, enum wl_protocol_logger_type direction,
                                   const struct wl_protocol_logger_message *message)
{
    (void)data;
    if (protocol_trace_count >= 512) return;
    const char *resource = message->resource ? wl_resource_get_class(message->resource) : "display";
    fprintf(stderr, "maiOS Wayland trace: %s %s.%s\n",
            direction == WL_PROTOCOL_LOGGER_REQUEST ? "pedido" : "evento",
            resource, message->message->name);
    if (!strcmp(resource, "wl_registry") &&
        !strcmp(message->message->name, "global") &&
        direction == WL_PROTOCOL_LOGGER_EVENT && message->arguments_count >= 3)
        fprintf(stderr, "maiOS Wayland trace: global anunciado '%s' versao %u\n",
                message->arguments[1].s, message->arguments[2].u);
    if (!strcmp(resource, "wl_registry") &&
        !strcmp(message->message->name, "bind") &&
        direction == WL_PROTOCOL_LOGGER_REQUEST && message->arguments_count >= 2)
        fprintf(stderr, "maiOS Wayland trace: global solicitado '%s'\n",
                message->arguments[1].s);
    ++protocol_trace_count;
}

static void keyboard_enter(struct wl_resource *resource, struct wl_resource *surface);
static void render_surface(surface_t *surface);

static surface_t *visible_toplevel(void)
{
    surface_t *visible = NULL;
    for (unsigned int i = 0; i < MAX_SURFACES; ++i) {
        surface_t *surface = &surfaces[i];
        if (surface->toplevel && surface->mapped &&
            (!visible || surface->map_order > visible->map_order))
            visible = surface;
    }
    return visible;
}

static int owns_surface(struct input_binding *binding, struct wl_resource *surface)
{
    return surface && wl_resource_get_client(binding->resource) == wl_resource_get_client(surface);
}

static void update_keyboard_focus(void)
{
    surface_t *visible = visible_toplevel();
    struct wl_resource *focus = visible ? visible->resource : NULL;
    if (focus == keyboard_focus) return;
    struct input_binding *binding;
    wl_list_for_each(binding, &keyboards, link) {
        if (owns_surface(binding, keyboard_focus))
            wl_keyboard_send_leave(binding->resource, ++serial_number, keyboard_focus);
        if (owns_surface(binding, focus))
            keyboard_enter(binding->resource, focus);
    }
    keyboard_focus = focus;
}

static void destroy_input_binding(struct wl_resource *resource)
{
    struct input_binding *binding = wl_resource_get_user_data(resource);
    wl_list_remove(&binding->link);
    free(binding);
}

static int add_input_binding(struct wl_list *list, struct wl_resource *resource,
                             const void *implementation)
{
    struct input_binding *binding = calloc(1, sizeof(*binding));
    if (!binding) {
        wl_resource_post_no_memory(resource);
        wl_resource_destroy(resource);
        return 0;
    }
    binding->resource = resource;
    wl_list_insert(list, &binding->link);
    wl_resource_set_implementation(resource, implementation, binding, destroy_input_binding);
    return 1;
}

static long maios_call(long number, uintptr_t a1, uintptr_t a2)
{
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(number), "D"(a1), "S"(a2)
                     : "rcx", "r11", "memory");
    return result;
}

static void prepare_gtk_cursor_settings(void)
{
    static const char path[] = "/tmp/.config/gtk-3.0/settings.ini";
    static const char settings[] =
        "[Settings]\n"
        "gtk-cursor-theme-name=Adwaita\n"
        "gtk-cursor-theme-size=24\n";
    (void)maios_call(83, (uintptr_t)"/tmp/.config", 0755);
    (void)maios_call(83, (uintptr_t)"/tmp/.config/gtk-3.0", 0755);
    setenv("XDG_CONFIG_HOME", "/tmp/.config", 1);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fprintf(stderr, "maiOS Firefox: nao foi possivel gravar settings.ini do GTK\n");
        return;
    }
    if (write(fd, settings, sizeof(settings) - 1) != (ssize_t)(sizeof(settings) - 1))
        fprintf(stderr, "maiOS Firefox: falha ao gravar tema do cursor no GTK\n");
    close(fd);
}

static int present_frame(void)
{
    display_update_t update = {
        .pixels = (uintptr_t)frame, .stride = SURFACE_WIDTH * sizeof(uint32_t),
        .width = SURFACE_WIDTH, .height = SURFACE_HEIGHT
    };
    return maios_call(MAIOS_SYS_DISPLAY_PRESENT, (uintptr_t)&update, 0) == 0;
}

static surface_t *surface_from_resource(struct wl_resource *resource)
{
    return wl_resource_get_user_data(resource);
}

static void clear_pending_buffer(surface_t *surface)
{
    if (surface->pending_buffer) wl_list_remove(&surface->buffer_destroy.link);
    surface->pending_buffer = NULL;
}

static void pending_buffer_destroyed(struct wl_listener *listener, void *data)
{
    (void)data;
    surface_t *surface = wl_container_of(listener, surface, buffer_destroy);
    clear_pending_buffer(surface);
}

static void surface_resource_destroy(struct wl_resource *resource)
{
    surface_t *surface = surface_from_resource(resource);
    if (surface->pending_buffer) wl_buffer_send_release(surface->pending_buffer);
    clear_pending_buffer(surface);
    if (surface->subsurface) wl_resource_set_user_data(surface->subsurface, NULL);
    if (surface->xdg_surface) wl_resource_set_user_data(surface->xdg_surface, NULL);
    if (surface->toplevel) wl_resource_set_user_data(surface->toplevel, NULL);
    if (surface->popup) wl_resource_set_user_data(surface->popup, NULL);
    if (cursor_surface == resource) cursor_surface = NULL;
    struct input_binding *pointer;
    wl_list_for_each(pointer, &pointers, link)
        if (pointer->focus == resource) pointer->focus = NULL;
    if (keyboard_focus == resource) keyboard_focus = NULL;
    wl_list_remove(&surface->sibling);
    surface_t *child, *next;
    wl_list_for_each_safe(child, next, &surface->children, sibling) {
        wl_list_remove(&child->sibling);
        wl_list_init(&child->sibling);
        child->parent = NULL;
    }
    int was_visible = visible_toplevel() == surface;
    free(surface->pixels);
    *surface = (surface_t){0};
    if (was_visible) {
        update_keyboard_focus();
        render_surface(visible_toplevel());
    }
}

static void surface_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    wl_resource_destroy(resource);
}

static void surface_attach(struct wl_client *client, struct wl_resource *resource,
                           struct wl_resource *buffer, int32_t x, int32_t y)
{
    (void)client; (void)x; (void)y;
    surface_t *surface = surface_from_resource(resource);
    clear_pending_buffer(surface);
    surface->attached = 1;
    surface->pending_buffer = buffer;
    if (buffer) wl_resource_add_destroy_listener(buffer, &surface->buffer_destroy);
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

static void apply_buffer(surface_t *surface)
{
    if (!surface->attached) return;
    surface->attached = 0;
    struct wl_resource *buffer = surface->pending_buffer;
    clear_pending_buffer(surface);
    surface->mapped = 0;
    if (!buffer) return;
    struct wl_shm_buffer *shm = wl_shm_buffer_get(buffer);
    if (shm) {
        int width = wl_shm_buffer_get_width(shm);
        int height = wl_shm_buffer_get_height(shm);
        int stride = wl_shm_buffer_get_stride(shm);
        uint32_t format = wl_shm_buffer_get_format(shm);
        if (width > 0 && width <= 2048 && height > 0 && height <= 2048 &&
            stride >= width * 4 &&
            (format == WL_SHM_FORMAT_ARGB8888 || format == WL_SHM_FORMAT_XRGB8888)) {
            if (!surface->pixels)
                surface->pixels = malloc((size_t)SURFACE_WIDTH * SURFACE_HEIGHT * sizeof(uint32_t));
            if (!surface->pixels) {
                wl_buffer_send_release(buffer);
                return;
            }
            surface->width = width < SURFACE_WIDTH ? width : SURFACE_WIDTH;
            surface->height = height < SURFACE_HEIGHT ? height : SURFACE_HEIGHT;
            wl_shm_buffer_begin_access(shm);
            const uint8_t *pixels = wl_shm_buffer_get_data(shm);
            uint32_t *copy = surface->pixels;
            for (int y = 0; y < surface->height; ++y) {
                memcpy(copy + y * SURFACE_WIDTH, pixels + (size_t)y * stride,
                       (size_t)surface->width * sizeof(*copy));
                if (format == WL_SHM_FORMAT_XRGB8888)
                    for (int x = 0; x < surface->width; ++x)
                        copy[y * SURFACE_WIDTH + x] |= 0xff000000u;
            }
            wl_shm_buffer_end_access(shm);
            surface->mapped = 1;
        }
    }
    wl_buffer_send_release(buffer);
}

static void draw_surface_tree(surface_t *surface, int64_t x, int64_t y, uint32_t timestamp)
{
    if (!surface->mapped) return;
    surface_t *child;
    wl_list_for_each(child, &surface->children, sibling)
        if (!child->above_parent) draw_surface_tree(child, x + child->x, y + child->y, timestamp);

    const uint32_t *pixels = surface->pixels;
    for (int row = 0; row < surface->height; ++row) {
        if (y + row < 0 || y + row >= SURFACE_HEIGHT) continue;
        for (int col = 0; col < surface->width; ++col) {
            if (x + col < 0 || x + col >= SURFACE_WIDTH) continue;
            uint32_t source = pixels[row * SURFACE_WIDTH + col];
            uint32_t *target = &frame[(y + row) * SURFACE_WIDTH + x + col];
            unsigned int inverse_alpha = 255u - (source >> 24);
            uint32_t rb = ((*target & 0x00ff00ffu) * inverse_alpha >> 8) & 0x00ff00ffu;
            uint32_t g = ((*target & 0x0000ff00u) * inverse_alpha >> 8) & 0x0000ff00u;
            if (inverse_alpha != 255u)
                *target = (source & 0x00ffffffu) + rb + g;
        }
    }

    wl_list_for_each(child, &surface->children, sibling)
        if (child->above_parent) draw_surface_tree(child, x + child->x, y + child->y, timestamp);
    for (unsigned int i = 0; i < surface->frame_count; ++i) {
        wl_callback_send_done(surface->frames[i], timestamp);
        wl_resource_destroy(surface->frames[i]);
    }
    surface->frame_count = 0;
}

static void render_surface(surface_t *surface)
{
    if (!surface) return;
    while (surface->parent) surface = surface->parent;
    if (!surface->toplevel || !surface->mapped) return;
    for (size_t i = 0; i < sizeof(frame) / sizeof(frame[0]); ++i)
        frame[i] = 0x00241c23u;
    struct timespec now = {0};
    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t timestamp = (uint32_t)((uint64_t)now.tv_sec * 1000u + now.tv_nsec / 1000000u);
    draw_surface_tree(surface, 0, 0, timestamp);
    if (surface == visible_toplevel() && present_frame() && !first_frame_presented) {
        first_frame_presented = 1;
        fprintf(stderr, "maiOS Wayland: primeiro buffer exibido (%dx%d)\n",
                surface->width, surface->height);
    }
}

static void surface_commit(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    surface_t *surface = surface_from_resource(resource);
    if (startup_commit_count < 12) {
        fprintf(stderr, "maiOS Wayland: commit #%u buffer=%s configurada=%d\n",
                startup_commit_count + 1, surface->pending_buffer ? "sim" : "nao",
                surface->configured);
        ++startup_commit_count;
    }
    int was_mapped = surface->mapped;
    int was_visible = visible_toplevel() == surface;
    int had_buffer = surface->attached;
    apply_buffer(surface);
    if (resource == cursor_surface && had_buffer) send_cursor(surface);
    if (surface->toplevel && !was_mapped && surface->mapped)
        surface->map_order = ++next_map_order;
    surface_t *child;
    wl_list_for_each(child, &surface->children, sibling) {
        child->x = child->pending_x;
        child->y = child->pending_y;
    }
    if (surface->popup && !surface->configured) {
        surface->configured = 1;
        xdg_popup_send_configure(surface->popup, surface->popup_x, surface->popup_y,
                                 surface->popup_width, surface->popup_height);
        xdg_surface_send_configure(surface->xdg_surface, ++serial_number);
    }
    if (surface->toplevel && !surface->configured) {
        surface->configured = 1;
        uint32_t serial = ++serial_number;
        struct wl_array states;
        wl_array_init(&states);
        /* Leave room for GTK client-side decorations outside the window geometry. */
        xdg_toplevel_send_configure(surface->toplevel, SURFACE_WIDTH - 48,
                                    SURFACE_HEIGHT - 48, &states);
        xdg_surface_send_configure(surface->xdg_surface, serial);
        wl_array_release(&states);
    }
    if (!surface->parent || !surface->synchronized) render_surface(surface);
    update_keyboard_focus();
    if (was_visible && !surface->mapped) render_surface(visible_toplevel());
}

static void compositor_create_surface(struct wl_client *client,
                                      struct wl_resource *resource, uint32_t id)
{
    (void)resource;
    surface_t *surface = NULL;
    for (unsigned int i = 0; i < MAX_SURFACES; ++i)
        if (!surfaces[i].resource) { surface = &surfaces[i]; break; }
    if (!surface) {
        fprintf(stderr, "maiOS Wayland: sem superficies livres (MAX_SURFACES=%u)\n", MAX_SURFACES);
        wl_client_post_no_memory(client);
        return;
    }
    struct wl_resource *created = wl_resource_create(client, &wl_surface_interface, 4, id);
    if (!created) { wl_client_post_no_memory(client); return; }
    *surface = (surface_t){ .resource = created };
    wl_list_init(&surface->children);
    wl_list_init(&surface->sibling);
    surface->buffer_destroy.notify = pending_buffer_destroyed;
    wl_resource_set_implementation(created, &surface_impl, surface, surface_resource_destroy);
    if (startup_surface_count < 8) {
        fprintf(stderr, "maiOS Wayland: superficie #%u criada\n", startup_surface_count + 1);
        ++startup_surface_count;
    }
}

static void noop_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client; wl_resource_destroy(resource);
}

static void subsurface_destroyed(struct wl_resource *resource)
{
    surface_t *surface = wl_resource_get_user_data(resource);
    if (!surface) return;
    wl_list_remove(&surface->sibling);
    wl_list_init(&surface->sibling);
    surface->subsurface = NULL;
    surface->parent = NULL;
}

static void subsurface_position(struct wl_client *client, struct wl_resource *resource,
                                int32_t x, int32_t y)
{
    (void)client;
    surface_t *surface = wl_resource_get_user_data(resource);
    if (!surface) return;
    surface->pending_x = x;
    surface->pending_y = y;
}

static void subsurface_place(struct wl_resource *resource, struct wl_resource *reference,
                             int above)
{
    surface_t *surface = wl_resource_get_user_data(resource);
    if (!surface || !surface->parent) return;
    surface_t *other = surface_from_resource(reference);
    if (other == surface || (other != surface->parent && other->parent != surface->parent)) {
        wl_resource_post_error(resource, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                               "invalid subsurface sibling");
        return;
    }
    wl_list_remove(&surface->sibling);
    if (other == surface->parent) {
        struct wl_list *head = &other->children;
        struct wl_list *after = head;
        surface_t *child;
        wl_list_for_each(child, head, sibling) {
            if (child->above_parent) break;
            after = &child->sibling;
        }
        surface->above_parent = above;
        wl_list_insert(after, &surface->sibling);
    } else {
        surface->above_parent = other->above_parent;
        wl_list_insert(above ? &other->sibling : other->sibling.prev, &surface->sibling);
    }
}

static void subsurface_above(struct wl_client *client, struct wl_resource *resource,
                             struct wl_resource *reference)
{ (void)client; subsurface_place(resource, reference, 1); }

static void subsurface_below(struct wl_client *client, struct wl_resource *resource,
                             struct wl_resource *reference)
{ (void)client; subsurface_place(resource, reference, 0); }

static void subsurface_sync(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    surface_t *surface = wl_resource_get_user_data(resource);
    if (surface) surface->synchronized = 1;
}

static void subsurface_desync(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    surface_t *surface = wl_resource_get_user_data(resource);
    if (surface) {
        surface->synchronized = 0;
        render_surface(surface);
    }
}

static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = noop_destroy, .set_position = subsurface_position,
    .place_above = subsurface_above, .place_below = subsurface_below,
    .set_sync = subsurface_sync, .set_desync = subsurface_desync
};

static void subcompositor_get_subsurface(struct wl_client *client, struct wl_resource *resource,
                                         uint32_t id, struct wl_resource *child_resource,
                                         struct wl_resource *parent_resource)
{
    surface_t *child = surface_from_resource(child_resource);
    surface_t *parent = surface_from_resource(parent_resource);
    for (surface_t *ancestor = parent; ancestor; ancestor = ancestor->parent) {
        if (ancestor == child) {
            wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                                   "subsurface would create a cycle");
            return;
        }
    }
    if (child->subsurface || child->xdg_surface) {
        wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                               "surface already has a role");
        return;
    }
    child->subsurface = wl_resource_create(client, &wl_subsurface_interface, 1, id);
    if (!child->subsurface) { wl_client_post_no_memory(client); return; }
    child->parent = parent;
    child->synchronized = 1;
    child->above_parent = 1;
    wl_list_insert(parent->children.prev, &child->sibling);
    wl_resource_set_implementation(child->subsurface, &subsurface_impl, child,
                                   subsurface_destroyed);
}

static const struct wl_subcompositor_interface subcompositor_impl = {
    .destroy = noop_destroy, .get_subsurface = subcompositor_get_subsurface
};

static void bind_subcompositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &wl_subcompositor_interface,
                                                       version, id);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &subcompositor_impl, NULL, NULL);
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

static void keyboard_enter(struct wl_resource *resource, struct wl_resource *surface)
{
    if (!resource || !surface) return;
    struct wl_array keys;
    wl_array_init(&keys);
    wl_keyboard_send_enter(resource, ++serial_number, surface, &keys);
    wl_keyboard_send_modifiers(resource, serial_number, 0, 0, 0, 0);
    wl_array_release(&keys);
}

static const struct wl_keyboard_interface keyboard_impl = { .release = noop_destroy };

/* Evdev code of the first spare key that carries Latin-1 characters. The
 * kernel delivers characters, not scancodes, so ç, á, ã and the rest of
 * Latin-1 (0xA0-0xFF) go on 48 otherwise unused keys of two levels each. */
enum { LATIN1_FIRST_KEY = 200 };

static char *make_keymap(void)
{
    char symbols[8192];
    size_t used = 0;
    for (unsigned int key = 0; key < 48; ++key) {
        char lower[64], upper[64];
        xkb_keysym_get_name(0xA0 + 2 * key, lower, sizeof(lower));
        xkb_keysym_get_name(0xA1 + 2 * key, upper, sizeof(upper));
        used += (size_t)snprintf(symbols + used, sizeof(symbols) - used,
            "key <I%u> { type = \"TWO_LEVEL\", [ %s, %s ] };\n",
            LATIN1_FIRST_KEY + 8 + key, lower, upper);
    }
    char source[12288];
    snprintf(source, sizeof(source),
        "xkb_keymap {\n"
        "xkb_keycodes { include \"evdev+aliases(qwerty)\" };\n"
        "xkb_types { include \"complete\" };\n"
        "xkb_compat { include \"complete\" };\n"
        "xkb_symbols { include \"pc+us+inet(evdev)\"\n%s};\n"
        "};\n", symbols);
    struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!context) return NULL;
    struct xkb_keymap *keymap = xkb_keymap_new_from_string(
        context, source, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    xkb_context_unref(context);
    if (!keymap) return NULL;
    char *text = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    xkb_keymap_unref(keymap);
    return text;
}

static void seat_get_keyboard(struct wl_client *client, struct wl_resource *seat, uint32_t id)
{
    (void)seat;
    struct wl_resource *resource = wl_resource_create(client, &wl_keyboard_interface, 4, id);
    if (!resource) { wl_client_post_no_memory(client); return; }
    if (!add_input_binding(&keyboards, resource, &keyboard_impl)) return;
    const char name[] = "maiOS-xkb-keymap";
    int fd = (int)maios_call(319, (uintptr_t)name, 1);
    if (fd < 0) {
        wl_client_post_no_memory(client);
        return;
    }
    char *text = make_keymap();
    size_t size = text ? strlen(text) + 1 : 0;
    if (size && (maios_call(77, (uintptr_t)fd, size) < 0 ||
                 write(fd, text, size) != (ssize_t)size))
        size = 0;
    wl_keyboard_send_keymap(resource, size ? WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1
                                         : WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP,
                            fd, (uint32_t)size);
    free(text);
    close(fd);
    if (owns_surface(wl_resource_get_user_data(resource), keyboard_focus))
        keyboard_enter(resource, keyboard_focus);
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

/* Hands the cursor image to the kernel, which draws it over the browser view. */
static void send_cursor(surface_t *surface)
{
    struct maios_display_cursor cursor = {0};
    static uint32_t image[MAIOS_CURSOR_MAX * MAIOS_CURSOR_MAX];
    if (surface && surface->mapped && surface->pixels) {
        cursor.width = surface->width < MAIOS_CURSOR_MAX ? (uint32_t)surface->width : MAIOS_CURSOR_MAX;
        cursor.height = surface->height < MAIOS_CURSOR_MAX ? (uint32_t)surface->height : MAIOS_CURSOR_MAX;
        for (uint32_t row = 0; row < cursor.height; ++row)
            memcpy(image + row * cursor.width, surface->pixels + row * SURFACE_WIDTH,
                   cursor.width * sizeof(uint32_t));
        cursor.pixels = (uint64_t)(uintptr_t)image;
        cursor.hotspot_x = cursor_hotspot_x;
        cursor.hotspot_y = cursor_hotspot_y;
    }
    (void)maios_call(MAIOS_SYS_DISPLAY_CURSOR, (uintptr_t)&cursor, 0);
}

static void pointer_set_cursor(struct wl_client *client, struct wl_resource *resource,
                               uint32_t serial, struct wl_resource *surface,
                               int32_t x, int32_t y)
{
    (void)client; (void)resource; (void)serial;
    cursor_surface = surface;
    cursor_hotspot_x = x;
    cursor_hotspot_y = y;
    /* A NULL surface hides the pointer; otherwise show what it already holds. */
    send_cursor(surface ? surface_from_resource(surface) : NULL);
}
static const struct wl_pointer_interface pointer_impl = {
    .set_cursor = pointer_set_cursor, .release = noop_destroy
};
static void seat_get_pointer(struct wl_client *client, struct wl_resource *seat, uint32_t id)
{
    (void)seat;
    struct wl_resource *resource = wl_resource_create(client, &wl_pointer_interface, 5, id);
    if (!resource) { wl_client_post_no_memory(client); return; }
    add_input_binding(&pointers, resource, &pointer_impl);
}

static void deliver_key_with_shift(uint32_t key, int shift)
{
    struct input_binding *binding;
    wl_list_for_each(binding, &keyboards, link) {
        if (!owns_surface(binding, keyboard_focus)) continue;
        struct wl_resource *resource = binding->resource;
        if (shift) {
            wl_keyboard_send_key(resource, ++serial_number, input_time, 42, WL_KEYBOARD_KEY_STATE_PRESSED);
            wl_keyboard_send_modifiers(resource, ++serial_number, 1, 0, 0, 0);
        }
        wl_keyboard_send_key(resource, ++serial_number, input_time, key, WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_keyboard_send_key(resource, ++serial_number, input_time, key, WL_KEYBOARD_KEY_STATE_RELEASED);
        if (shift) {
            wl_keyboard_send_key(resource, ++serial_number, input_time, 42, WL_KEYBOARD_KEY_STATE_RELEASED);
            wl_keyboard_send_modifiers(resource, ++serial_number, 0, 0, 0, 0);
        }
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
    if (character >= 0xA0 && character <= 0xFF) {
        deliver_key_with_shift(LATIN1_FIRST_KEY + (character - 0xA0) / 2, (character - 0xA0) & 1);
        return;
    }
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

/* Topmost mapped popup in the tree that contains the frame point. */
static surface_t *popup_at(surface_t *surface, int64_t origin_x, int64_t origin_y,
                           int px, int py, int64_t *hit_x, int64_t *hit_y)
{
    surface_t *found = NULL, *child;
    wl_list_for_each(child, &surface->children, sibling) {
        if (!child->mapped) continue;
        int64_t cx = origin_x + child->x, cy = origin_y + child->y;
        surface_t *inner = popup_at(child, cx, cy, px, py, hit_x, hit_y);
        if (inner) found = inner;
        else if (child->popup && px >= cx && py >= cy &&
                 px < cx + child->width && py < cy + child->height) {
            found = child;
            *hit_x = cx;
            *hit_y = cy;
        }
    }
    return found;
}

static void deliver_pointer(const struct maios_display_event *input)
{
    surface_t *surface = visible_toplevel();
    struct wl_resource *focus = surface && input->x >= 0 && input->y >= 0
                                ? surface->resource : NULL;
    int local_x = input->x, local_y = input->y;
    if (focus) {
        int64_t hit_x = 0, hit_y = 0;
        surface_t *popup = popup_at(surface, 0, 0, input->x, input->y, &hit_x, &hit_y);
        if (popup) {
            focus = popup->resource;
            local_x = input->x - (int)hit_x;
            local_y = input->y - (int)hit_y;
        }
    }
    wl_fixed_t x = wl_fixed_from_int(local_x), y = wl_fixed_from_int(local_y);
    struct input_binding *binding;
    wl_list_for_each(binding, &pointers, link) {
        struct wl_resource *resource = binding->resource;
        struct wl_resource *target = owns_surface(binding, focus) ? focus : NULL;
        if (!target && !binding->focus) continue;
        if (binding->focus != target) {
            if (binding->focus)
                wl_pointer_send_leave(resource, ++serial_number, binding->focus);
            if (target)
                wl_pointer_send_enter(resource, ++serial_number, target, x, y);
            binding->focus = target;
        } else {
            wl_pointer_send_motion(resource, input_time, x, y);
        }
        if (target && input->type == MAIOS_DISPLAY_BUTTON) {
            uint32_t button = input->value == 1 ? 0x110u : input->value == 2 ? 0x111u : 0x112u;
            wl_pointer_send_button(resource, ++serial_number, input_time, button,
                input->pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
        }
        if (wl_resource_get_version(resource) >= 5) wl_pointer_send_frame(resource);
    }
}

/* Mouse wheel: one notch is 15 units in libinput's convention. */
static void deliver_axis(int32_t steps)
{
    struct input_binding *binding;
    wl_list_for_each(binding, &pointers, link) {
        struct wl_resource *resource = binding->resource;
        if (!binding->focus) continue;
        int version = wl_resource_get_version(resource);
        if (version >= 5) {
            wl_pointer_send_axis_source(resource, WL_POINTER_AXIS_SOURCE_WHEEL);
            wl_pointer_send_axis_discrete(resource, WL_POINTER_AXIS_VERTICAL_SCROLL, steps);
        }
        wl_pointer_send_axis(resource, input_time, WL_POINTER_AXIS_VERTICAL_SCROLL,
                             wl_fixed_from_int(steps * 15));
        if (version >= 5) wl_pointer_send_frame(resource);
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
    } else if (input.type == MAIOS_DISPLAY_POINTER || input.type == MAIOS_DISPLAY_BUTTON) {
        deliver_pointer(&input);
    } else if (input.type == MAIOS_DISPLAY_AXIS && (int32_t)input.value) {
        deliver_axis((int32_t)input.value);
    }
}

static void bind_compositor(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &wl_compositor_interface,
                                                       version > 4 ? 4 : version, id);
    if (resource) wl_resource_set_implementation(resource, &compositor_impl, NULL, NULL);
    fprintf(stderr, "maiOS Wayland: cliente associou wl_compositor\n");
}

static void xdg_wm_destroy(struct wl_client *client, struct wl_resource *resource)
{ (void)client; wl_resource_destroy(resource); }

static void positioner_free(struct wl_resource *resource)
{
    free(wl_resource_get_user_data(resource));
}
static positioner_t *positioner_of(struct wl_resource *resource)
{
    return wl_resource_get_user_data(resource);
}
static void positioner_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{
    (void)c;
    if (w <= 0 || h <= 0) {
        wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid popup size");
        return;
    }
    positioner_of(r)->width = w;
    positioner_of(r)->height = h;
}
static void positioner_anchor_rect(struct wl_client *c, struct wl_resource *r,
                                   int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void)c;
    if (w < 0 || h < 0) {
        wl_resource_post_error(r, XDG_POSITIONER_ERROR_INVALID_INPUT, "invalid anchor rect");
        return;
    }
    positioner_t *p = positioner_of(r);
    p->anchor_x = x; p->anchor_y = y; p->anchor_width = w; p->anchor_height = h;
}
static void positioner_anchor(struct wl_client *c, struct wl_resource *r, uint32_t anchor)
{ (void)c; positioner_of(r)->anchor = anchor; }
static void positioner_gravity(struct wl_client *c, struct wl_resource *r, uint32_t gravity)
{ (void)c; positioner_of(r)->gravity = gravity; }
static void positioner_constraint(struct wl_client *c, struct wl_resource *r, uint32_t adjustment)
{ (void)c; positioner_of(r)->constraint = adjustment; }
static void positioner_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y)
{ (void)c; positioner_of(r)->offset_x = x; positioner_of(r)->offset_y = y; }
static void positioner_reactive(struct wl_client *c, struct wl_resource *r)
{ (void)c; (void)r; }
static void positioner_parent_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{ (void)c; (void)r; (void)w; (void)h; }
static void positioner_parent_configure(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{ (void)c; (void)r; (void)serial; }

static const struct xdg_positioner_interface positioner_impl = {
    .destroy = noop_destroy, .set_size = positioner_size,
    .set_anchor_rect = positioner_anchor_rect, .set_anchor = positioner_anchor,
    .set_gravity = positioner_gravity, .set_constraint_adjustment = positioner_constraint,
    .set_offset = positioner_offset, .set_reactive = positioner_reactive,
    .set_parent_size = positioner_parent_size, .set_parent_configure = positioner_parent_configure
};

static void xdg_positioner_create(struct wl_client *client, struct wl_resource *resource,
                                  uint32_t id)
{
    positioner_t *state = calloc(1, sizeof(*state));
    if (!state) { wl_client_post_no_memory(client); return; }
    struct wl_resource *positioner = wl_resource_create(client, &xdg_positioner_interface,
                                                        wl_resource_get_version(resource), id);
    if (!positioner) { free(state); wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(positioner, &positioner_impl, state, positioner_free);
}

static void xdg_get_surface(struct wl_client *client, struct wl_resource *resource,
                            uint32_t id, struct wl_resource *wl_surface)
{
    (void)resource;
    surface_t *surface = surface_from_resource(wl_surface);
    if (!surface) return;
    struct wl_resource *xdg = wl_resource_create(client, &xdg_surface_interface,
                                                 wl_resource_get_version(resource), id);
    if (!xdg) { wl_client_post_no_memory(client); return; }
    surface->xdg_surface = xdg;
    wl_resource_set_user_data(xdg, surface);
    extern const struct xdg_surface_interface maios_xdg_surface_impl;
    wl_resource_set_implementation(xdg, &maios_xdg_surface_impl, surface, NULL);
    fprintf(stderr, "maiOS Wayland: xdg_surface associado a uma superficie\n");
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
/* Absolute position of a surface inside the toplevel frame. */
static void surface_origin(const surface_t *surface, int64_t *x, int64_t *y)
{
    *x = *y = 0;
    for (; surface && surface->parent; surface = surface->parent) {
        *x += surface->x;
        *y += surface->y;
    }
}

/* xdg_positioner rules: anchor point on the anchor rectangle, gravity, offset,
 * then slide back inside the screen when the client allows it. */
static void place_popup(surface_t *popup, surface_t *parent, const positioner_t *p)
{
    int32_t ax = p->anchor_x + p->anchor_width / 2, ay = p->anchor_y + p->anchor_height / 2;
    switch (p->anchor) {
    case XDG_POSITIONER_ANCHOR_LEFT: case XDG_POSITIONER_ANCHOR_TOP_LEFT:
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT: ax = p->anchor_x; break;
    case XDG_POSITIONER_ANCHOR_RIGHT: case XDG_POSITIONER_ANCHOR_TOP_RIGHT:
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT: ax = p->anchor_x + p->anchor_width; break;
    default: break;
    }
    switch (p->anchor) {
    case XDG_POSITIONER_ANCHOR_TOP: case XDG_POSITIONER_ANCHOR_TOP_LEFT:
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT: ay = p->anchor_y; break;
    case XDG_POSITIONER_ANCHOR_BOTTOM: case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT:
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT: ay = p->anchor_y + p->anchor_height; break;
    default: break;
    }
    int32_t x = ax - p->width / 2, y = ay - p->height / 2;
    switch (p->gravity) {
    case XDG_POSITIONER_GRAVITY_LEFT: case XDG_POSITIONER_GRAVITY_TOP_LEFT:
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT: x = ax - p->width; break;
    case XDG_POSITIONER_GRAVITY_RIGHT: case XDG_POSITIONER_GRAVITY_TOP_RIGHT:
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT: x = ax; break;
    default: break;
    }
    switch (p->gravity) {
    case XDG_POSITIONER_GRAVITY_TOP: case XDG_POSITIONER_GRAVITY_TOP_LEFT:
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT: y = ay - p->height; break;
    case XDG_POSITIONER_GRAVITY_BOTTOM: case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT:
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT: y = ay; break;
    default: break;
    }
    x += p->offset_x;
    y += p->offset_y;
    /* Parent geometry origin inside the frame, to keep the popup on screen. */
    int64_t px, py;
    surface_origin(parent, &px, &py);
    px += parent->geometry_x;
    py += parent->geometry_y;
    if (p->constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X) {
        if (px + x + p->width > SURFACE_WIDTH) x = (int32_t)(SURFACE_WIDTH - p->width - px);
        if (px + x < 0) x = (int32_t)-px;
    }
    if (p->constraint & XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y) {
        if (py + y + p->height > SURFACE_HEIGHT) y = (int32_t)(SURFACE_HEIGHT - p->height - py);
        if (py + y < 0) y = (int32_t)-py;
    }
    popup->popup_x = x;
    popup->popup_y = y;
    popup->popup_width = p->width;
    popup->popup_height = p->height;
    /* Surface position in parent-surface coordinates (both have geometry offsets). */
    popup->x = popup->pending_x = parent->geometry_x + x - popup->geometry_x;
    popup->y = popup->pending_y = parent->geometry_y + y - popup->geometry_y;
}

static void detach_popup(surface_t *surface)
{
    surface_t *root = surface;
    while (root->parent) root = root->parent;
    wl_list_remove(&surface->sibling);
    wl_list_init(&surface->sibling);
    surface->parent = NULL;
    surface->popup = NULL;
    surface->mapped = 0;
    surface->configured = 0;
    render_surface(root);
}

static void popup_destroy(struct wl_client *client, struct wl_resource *resource)
{
    (void)client;
    surface_t *surface = wl_resource_get_user_data(resource);
    if (surface) detach_popup(surface);
    wl_resource_destroy(resource);
}
static void popup_grab(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat,
                       uint32_t serial)
{ (void)c; (void)r; (void)seat; (void)serial; }
static void popup_reposition(struct wl_client *client, struct wl_resource *resource,
                             struct wl_resource *positioner, uint32_t token)
{
    (void)client;
    surface_t *surface = wl_resource_get_user_data(resource);
    if (!surface || !surface->parent) return;
    place_popup(surface, surface->parent, positioner_of(positioner));
    xdg_popup_send_repositioned(resource, token);
    xdg_popup_send_configure(resource, surface->popup_x, surface->popup_y,
                             surface->popup_width, surface->popup_height);
    xdg_surface_send_configure(surface->xdg_surface, ++serial_number);
}
static const struct xdg_popup_interface popup_impl = {
    .destroy = popup_destroy, .grab = popup_grab, .reposition = popup_reposition
};

static void xdg_get_popup(struct wl_client *client, struct wl_resource *resource, uint32_t id,
                          struct wl_resource *parent_resource, struct wl_resource *positioner)
{
    surface_t *surface = wl_resource_get_user_data(resource);
    surface_t *parent = parent_resource ? wl_resource_get_user_data(parent_resource) : NULL;
    if (!surface) return;
    if (!parent) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT,
                               "popups need a parent on maiOS");
        return;
    }
    struct wl_resource *popup = wl_resource_create(client, &xdg_popup_interface,
                                                   wl_resource_get_version(resource), id);
    if (!popup) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(popup, &popup_impl, surface, NULL);
    surface->popup = popup;
    surface->configured = 0;
    surface->synchronized = 0;
    /* Draw above the parent, after its other children. */
    wl_list_remove(&surface->sibling);
    surface->parent = parent;
    surface->above_parent = 1;
    wl_list_insert(parent->children.prev, &surface->sibling);
    place_popup(surface, parent, positioner_of(positioner));
}
static void xdg_set_geometry(struct wl_client *client, struct wl_resource *resource,
                             int32_t x, int32_t y, int32_t width, int32_t height)
{
    (void)client; (void)width; (void)height;
    surface_t *surface = wl_resource_get_user_data(resource);
    if (!surface) return;
    surface->geometry_x = x;
    surface->geometry_y = y;
}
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
    int was_visible = surface && surface == visible_toplevel();
    if (surface) surface->toplevel = NULL;
    wl_resource_destroy(resource);
    if (was_visible) {
        update_keyboard_focus();
        render_surface(visible_toplevel());
    }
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
    struct wl_resource *toplevel = wl_resource_create(client, &xdg_toplevel_interface,
                                                       wl_resource_get_version(resource), id);
    if (!toplevel) { wl_client_post_no_memory(client); return; }
    surface->toplevel = toplevel;
    wl_resource_set_implementation(toplevel, &toplevel_impl, surface, NULL);
    if (wl_resource_get_version(toplevel) >= XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION) {
        struct wl_array capabilities;
        wl_array_init(&capabilities);
        xdg_toplevel_send_wm_capabilities(toplevel, &capabilities);
        wl_array_release(&capabilities);
    }
    fprintf(stderr, "maiOS Wayland: xdg_toplevel criado\n");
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
    if (wl_resource_get_version(resource) >= WL_OUTPUT_SCALE_SINCE_VERSION) {
        wl_output_send_scale(resource, 1);
        wl_output_send_done(resource);
    }
}

static void bind_xdg_wm(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *resource = wl_resource_create(client, &xdg_wm_base_interface,
                                                       version > 7 ? 7 : version, id);
    if (resource) wl_resource_set_implementation(resource, &xdg_wm_impl, NULL, NULL);
    fprintf(stderr, "maiOS Wayland: cliente associou xdg_wm_base\n");
}

/* The profile lives in /tmp (profile I/O on ext4 starves the compositor),
 * and maiOS empties /tmp at every Linux session. Cookies are kept on ext4:
 * restored before Firefox starts and saved when it exits. Firefox writes each
 * cookie right away to cookies.sqlite and its write-ahead log, so the pair is
 * complete even when the session ends without a clean Firefox shutdown. */
static const char cookie_store[] = "/root/.maios-firefox";
static const char *const cookie_files[] = { "cookies.sqlite", "cookies.sqlite-wal" };

static int copy_file(const char *from, const char *to)
{
    int in = open(from, O_RDONLY);
    if (in < 0) return 0;
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out < 0) { close(in); return 0; }
    char buffer[16384];
    int ok = 1;
    for (;;) {
        ssize_t count = read(in, buffer, sizeof(buffer));
        if (count < 0) { ok = 0; break; }
        if (count == 0) break;
        for (ssize_t done = 0; done < count;) {
            ssize_t written = write(out, buffer + done, (size_t)(count - done));
            if (written <= 0) { ok = 0; break; }
            done += written;
        }
        if (!ok) break;
    }
    close(in);
    if (close(out) < 0) ok = 0;
    return ok;
}

/* Copies cookies.sqlite and its log as a pair: a log left from another copy
 * of the database would be replayed into it, so a missing one is removed. */
static void copy_cookies(const char *from_dir, const char *to_dir)
{
    char from[256], to[256];
    snprintf(from, sizeof(from), "%s/%s", from_dir, cookie_files[0]);
    if (access(from, F_OK) != 0) return;
    for (size_t i = 0; i < sizeof(cookie_files) / sizeof(cookie_files[0]); ++i) {
        snprintf(from, sizeof(from), "%s/%s", from_dir, cookie_files[i]);
        snprintf(to, sizeof(to), "%s/%s", to_dir, cookie_files[i]);
        if (access(from, F_OK) == 0) {
            if (!copy_file(from, to))
                fprintf(stderr, "maiOS Firefox: falha ao copiar %s para %s\n", from, to);
        } else {
            (void)unlink(to);
        }
    }
}

int main(int argc, char **argv)
{
    const char *browser = argc > 1 ? argv[1] : "/apps/firefox/firefox";
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    setenv("WAYLAND_DISPLAY", "wayland-0", 1);
    setenv("HOME", "/tmp", 1);
    long tmp_result = maios_call(83, (uintptr_t)"/tmp", 01777);
    long cache_result = maios_call(83, (uintptr_t)"/tmp/fontconfig", 01777);
    /* mkdir returns -EEXIST when a directory was left by a previous run. */
    if ((tmp_result < 0 && tmp_result != -17) ||
        (cache_result < 0 && cache_result != -17))
        fprintf(stderr, "maiOS Firefox: nao foi possivel preparar /tmp/fontconfig\n");
    /* A forced QEMU reset can leave Wayland's lockfile on the maiOS disk. */
    (void)maios_call(87, (uintptr_t)"/tmp/wayland-0.lock", 0);
    display = wl_display_create();
    if (!display) {
        fprintf(stderr, "maiOS Wayland: wl_display_create failed, errno=%d (%s)\n",
                errno, strerror(errno));
        return 2;
    }
    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    wl_list_init(&keyboards);
    wl_list_init(&pointers);
    wl_list_init(&client_created_listener.link);
    client_created_listener.notify = trace_client_created;
    wl_display_add_client_created_listener(display, &client_created_listener);
    if (!wl_global_create(display, &wl_compositor_interface, 4, NULL, bind_compositor) ||
        !wl_global_create(display, &wl_subcompositor_interface, 1, NULL, bind_subcompositor) ||
        !wl_global_create(display, &wl_data_device_manager_interface, 4, NULL, bind_data_manager) ||
        !wl_global_create(display, &wl_seat_interface, 7, NULL, bind_seat) ||
        !wl_global_create(display, &wl_output_interface, 2, NULL, bind_output) ||
        !wl_global_create(display, &xdg_wm_base_interface, 7, NULL, bind_xdg_wm) ||
        wl_display_init_shm(display) < 0) return 3;
    if (!wl_display_add_protocol_logger(display, trace_wayland_protocol, NULL)) {
        fprintf(stderr, "maiOS Wayland: nao foi possivel ativar rastreamento do protocolo\n");
        return 3;
    }
    if (wl_display_add_socket(display, "wayland-0") < 0) {
        fprintf(stderr, "maiOS Wayland: could not create /tmp/wayland-0 socket\n");
        return 4;
    }
    fprintf(stderr, "maiOS Wayland: compositor pronto; iniciando Firefox\n");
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
    setenv("GSETTINGS_SCHEMA_DIR", "/apps/firefox/schemas", 1);
    setenv("NO_AT_BRIDGE", "1", 1);
    setenv("GTK_A11Y", "none", 1);
    setenv("XKB_CONFIG_ROOT", "/apps/firefox/xkb", 1);
    setenv("XDG_RUNTIME_DIR", "/tmp", 1);
    setenv("LD_LIBRARY_PATH", "/apps/firefox/lib:/apps/firefox", 1);
    setenv("FONTCONFIG_FILE", "/apps/firefox/fonts.conf", 1);
    setenv("XCURSOR_THEME", "Adwaita", 1);
    setenv("XCURSOR_PATH", "/apps/firefox/icons", 1);
    prepare_gtk_cursor_settings();

    const char profile[] = "/tmp/firefox-profile";
    const char profile_lock[] = "/tmp/firefox-profile/parent.lock";
    const char profile_parent_lock[] = "/tmp/firefox-profile/.parentlock";
    const char profile_legacy_lock[] = "/tmp/firefox-profile/lock";
    (void)maios_call(83, (uintptr_t)profile, 0700); /* mkdir; EEXIST is fine */
    (void)maios_call(87, (uintptr_t)profile_lock, 0);
    (void)maios_call(87, (uintptr_t)profile_parent_lock, 0);
    (void)maios_call(87, (uintptr_t)profile_legacy_lock, 0);
    (void)maios_call(83, (uintptr_t)cookie_store, 0700); /* EEXIST is fine */
    copy_cookies(cookie_store, profile);

    browser_pid = fork();
    if (browser_pid < 0) return 5;
    if (browser_pid == 0) {
        char *const args[] = { (char *)browser, (char *)"--new-instance",
                               (char *)"--no-remote", (char *)"--profile",
                               (char *)profile, (char *)"--new-window",
                               (char *)"about:blank", NULL };
        execv(browser, args);
        fprintf(stderr, "maiOS Wayland: exec of Firefox failed, errno=%d\n", errno);
        _exit(127);
    }
    fprintf(stderr, "maiOS Wayland: processo Firefox iniciado (pid=%d)\n", (int)browser_pid);
    while (waitpid(browser_pid, &browser_status, WNOHANG) == 0) {
        errno = 0;
        int dispatch_result = wl_event_loop_dispatch(loop, 15);
        if (wayland_client_seen && dispatch_trace_count < 24) {
            fprintf(stderr, "maiOS Wayland: despacho apos cliente #%u resultado=%d errno=%d\n",
                    dispatch_trace_count + 1, dispatch_result, errno);
            ++dispatch_trace_count;
        }
        wl_display_flush_clients(display);
        dispatch_input();
        if (quit_requested) break;
    }
    copy_cookies(profile, cookie_store);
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
