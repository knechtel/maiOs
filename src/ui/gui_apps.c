/* NetSurf e Firefox: o quadro que eles desenham, numa janela do desktop, e os
 * eventos de teclado e mouse que recebem. */
#include "console.h"
#include "desktop_theme.h"
#include "gui.h"
#include "linux_console.h"
#include "linux_signal.h"
#include "memory.h"
#include "net.h"
#include "scheduler.h"
#include "system.h"

enum { NETSURF_WIDTH = 640, NETSURF_HEIGHT = 400, EVENT_QUEUE = 128, APPS = 2 };
#define QUIT_TICKS 500u /* depois disso, um programa que não fecha é morto */

typedef struct {
    uint32_t pid;                      /* 0: fechado */
    uint32_t width, height;
    uint32_t *frame;
    uint8_t connected, presented, painted;      /* já falou com a tela; já tem o que mostrar */
    uint64_t started_at, quit_at;
    volatile uint32_t damage_x0, damage_y0, damage_x1, damage_y1; /* x1 0: nada mudou */
    struct maios_display_event events[EVENT_QUEUE];
    unsigned int event_first, event_count;
    volatile uint32_t event_generation;
    int pointer_x, pointer_y, buttons; /* últimos enviados */
    uint8_t has_cursor, cursor_changed;
    struct maios_display_cursor cursor;
    uint32_t cursor_pixels[MAIOS_CURSOR_MAX * MAIOS_CURSOR_MAX];
} app_t;

static uint32_t netsurf_frame[NETSURF_WIDTH * NETSURF_HEIGHT];
static uint32_t firefox_frame[MAIOS_FIREFOX_WIDTH * MAIOS_FIREFOX_HEIGHT];
static app_t apps[APPS] = {
    { .width = NETSURF_WIDTH, .height = NETSURF_HEIGHT, .frame = netsurf_frame },
    { .width = MAIOS_FIREFOX_WIDTH, .height = MAIOS_FIREFOX_HEIGHT, .frame = firefox_frame }
};

int gui_browser_focused;
const char *gui_app_error;
const char gui_netsurf_binary[] = "/apps/netsurf/bin/nsfb";
int gui_netsurf_available;
const char gui_firefox_compositor[] = "/apps/firefox/bin/maios-wayland";
int gui_firefox_available;

static app_t *app_of(int window) { return &apps[window - GUI_NETSURF]; }
static int app_window(const app_t *app) { return GUI_NETSURF + (int)(app - apps); }
static unsigned int app_owner(const app_t *app)
{
    return app == apps ? LINUX_OWNER_NETSURF : LINUX_OWNER_FIREFOX;
}

int gui_app_running(int window) { return app_of(window)->pid != 0; }

/* Tamanho inicial da janela: o quadro inteiro, ou o que couber na tela. */
void gui_app_size(int window, int *w, int *h)
{
    const app_t *app = app_of(window);
    int max_w = gui_ui_width - 16, max_h = gui_ui_height - GUI_BAR_HEIGHT - GUI_DOCK_RESERVE - 8 - 33;
    *w = gui_logical((int)app->width); *h = gui_logical((int)app->height);
    if (*w > max_w) { *h = *h * max_w / *w; *w = max_w; }
    if (*h > max_h) { *w = *w * max_h / *h; *h = max_h; }
    *h += 33;
}

/* Onde o quadro aparece, em pixels: inteiro e com a mesma proporção. */
static void app_view(const app_t *app, int x, int y, int w, int h, tile_rect_t *view)
{
    int left = gui_scaled(x), top = gui_scaled(y), width = gui_scaled(x + w) - left, height = gui_scaled(y + h) - top;
    if (width < 1) width = 1;
    if (height < 1) height = 1;
    int fit_w = width, fit_h = (int)((uint32_t)width * app->height / app->width);
    if (fit_h > height) { fit_h = height; fit_w = (int)((uint32_t)height * app->width / app->height); }
    if (fit_w < 1) fit_w = 1;
    if (fit_h < 1) fit_h = 1;
    *view = (tile_rect_t){left + (width - fit_w) / 2, top + (height - fit_h) / 2, fit_w, fit_h};
}

static void app_window_view(const app_t *app, tile_rect_t *view)
{
    int x, y, w, h;
    gui_content_bounds(app_window(app), &x, &y, &w, &h);
    app_view(app, x, y + 33, w, h - 33, view);
}

static void app_draw_region(const app_t *app, const tile_rect_t *view, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    uint32_t width = (uint32_t)view->w, height = (uint32_t)view->h;
    uint32_t left = x0 * width / app->width, right = (x1 * width + app->width - 1) / app->width;
    uint32_t top = y0 * height / app->height, bottom = (y1 * height + app->height - 1) / app->height;
    if (right > width) right = width;
    if (bottom > height) bottom = height;
    for (uint32_t y = top; y < bottom; ++y) {
        const uint32_t *row = app->frame + y * app->height / height * app->width;
        if (width == app->width)
            for (uint32_t x = left; x < right; ++x) gui_pixel(view->x + (int)x, view->y + (int)y, row[x]);
        else
            for (uint32_t x = left; x < right; ++x)
                gui_pixel(view->x + (int)x, view->y + (int)y, row[x * app->width / width]);
    }
}

/* ---- Chamadas dos programas ------------------------------------------------ */

static int64_t present(app_t *app, uint64_t argument)
{
    struct maios_display_update update;
    if (!memory_copy_from_user(&update, argument, sizeof(update))) return -14;
    if (update.x >= app->width || update.y >= app->height ||
        update.width > app->width - update.x || update.height > app->height - update.y ||
        update.stride != app->width * sizeof(uint32_t) ||
        update.pixels >= MAIOS_USER_LIMIT - (uint64_t)update.stride * app->height)
        return -22;
    if (!update.width || !update.height) return 0;
    for (uint32_t row = update.y; row < update.y + update.height; ++row)
        if (!memory_copy_from_user(app->frame + row * app->width + update.x,
                                   update.pixels + (uint64_t)row * update.stride + 4u * update.x,
                                   update.width * sizeof(uint32_t))) return -14;
    scheduler_critical_enter();
    if (!app->damage_x1) { app->damage_x0 = update.x; app->damage_y0 = update.y; }
    if (update.x < app->damage_x0) app->damage_x0 = update.x;
    if (update.y < app->damage_y0) app->damage_y0 = update.y;
    if (update.x + update.width > app->damage_x1) app->damage_x1 = update.x + update.width;
    if (update.y + update.height > app->damage_y1) app->damage_y1 = update.y + update.height;
    app->presented = 1; /* the splash stops; the frame replaces it */
    scheduler_critical_leave();
    return 0;
}

static int64_t next_event(app_t *app, uint64_t argument, int wait)
{
    if (!app->event_count && wait) {
        uint32_t seen = app->event_generation;
        (void)task_block_on_if_u32_unchanged((uint64_t)(uintptr_t)app->events, &app->event_generation,
                                             seen, scheduler_ticks() + 1u);
    }
    if (!app->event_count) return 0;
    struct maios_display_event event = app->events[app->event_first];
    app->event_first = (app->event_first + 1) % EVENT_QUEUE;
    --app->event_count;
    return memory_copy_to_user(argument, &event, sizeof(event)) ? 1 : -14;
}

static int64_t set_cursor(app_t *app, uint64_t argument)
{
    struct maios_display_cursor cursor;
    if (!memory_copy_from_user(&cursor, argument, sizeof(cursor))) return -14;
    if (cursor.width > MAIOS_CURSOR_MAX || cursor.height > MAIOS_CURSOR_MAX ||
        (cursor.width && !cursor.height)) return -22;
    if (cursor.width && !memory_copy_from_user(app->cursor_pixels, cursor.pixels,
            (size_t)cursor.width * cursor.height * sizeof(uint32_t))) return -14;
    app->cursor = cursor;
    app->has_cursor = app->cursor_changed = 1;
    return 0;
}

int64_t maios_display_syscall(uint64_t number, uint64_t argument, uint64_t timeout)
{
    unsigned int owner = linux_task_owner(task_current_id());
    if (owner != LINUX_OWNER_NETSURF && owner != LINUX_OWNER_FIREFOX) return -38;
    app_t *app = &apps[owner == LINUX_OWNER_FIREFOX];
    if (number == MAIOS_SYS_RESOLVE_IPV4) {
        char host[254];
        if (!timeout || timeout >= sizeof(host) ||
            !memory_copy_from_user(host, argument, timeout)) return -14;
        host[timeout] = 0;
        uint32_t address;
        if (!network_stack_ready ||
            (!parse_ipv4(host, &address) && !net_dns_resolve(host, &address))) return -2;
        return address;
    }
    if (number == MAIOS_SYS_DISPLAY_CURSOR) return set_cursor(app, argument);
    app->connected = 1;
    return number == MAIOS_SYS_DISPLAY_PRESENT ? present(app, argument) : next_event(app, argument, timeout != 0);
}

/* ---- Eventos ------------------------------------------------------------------ */

static void push_event(app_t *app, struct maios_display_event event)
{
    scheduler_critical_enter();
    struct maios_display_event *last =
        &app->events[(app->event_first + app->event_count + EVENT_QUEUE - 1) % EVENT_QUEUE];
    if (app->event_count && event.type == MAIOS_DISPLAY_POINTER && last->type == MAIOS_DISPLAY_POINTER) *last = event;
    else if (app->event_count < EVENT_QUEUE)
        app->events[(app->event_first + app->event_count++) % EVENT_QUEUE] = event;
    ++app->event_generation;
    (void)task_wake_key((uint64_t)(uintptr_t)app->events, UINT32_MAX);
    scheduler_critical_leave();
}

void gui_app_key(int window, uint8_t key)
{
    if (key == 0x8e) gui_app_quit(window); /* F10 */
    else push_event(app_of(window), (struct maios_display_event){ .type = MAIOS_DISPLAY_KEY, .value = key });
}

/* The pointer moved or a button changed: tells the browser under it, or the one
 * where a button is still down, which goes on receiving it outside the window. */
void gui_apps_pointer(int old_buttons, int wheel)
{
    int changed = old_buttons ^ gui_mouse_buttons, free = gui_pointer_free();
    int under = free ? gui_window_at(gui_logical(gui_mouse_x), gui_logical(gui_mouse_y)) : 0;
    for (app_t *app = apps; app < apps + APPS; ++app) {
        if (!app->pid || (!app->buttons && under != app_window(app))) continue;
        tile_rect_t view;
        app_window_view(app, &view);
        int dx = gui_mouse_x - view.x, dy = gui_mouse_y - view.y;
        int inside = dx >= 0 && dy >= 0 && dx < view.w && dy < view.h;
        if (!inside && !app->buttons) continue;
        if (dx < 0) dx = 0;
        if (dy < 0) dy = 0;
        if (dx >= view.w) dx = view.w - 1;
        if (dy >= view.h) dy = view.h - 1;
        int x = dx * (int)app->width / view.w, y = dy * (int)app->height / view.h;
        if (x != app->pointer_x || y != app->pointer_y) {
            push_event(app, (struct maios_display_event){ .type = MAIOS_DISPLAY_POINTER, .x = x, .y = y });
            app->pointer_x = x; app->pointer_y = y;
        }
        for (int bit = 0; bit < 3; ++bit) {
            int mask = 1 << bit, pressed = gui_mouse_buttons & mask;
            if (!(changed & mask) || (pressed ? !inside : !(app->buttons & mask))) continue;
            app->buttons = pressed ? app->buttons | mask : app->buttons & ~mask;
            push_event(app, (struct maios_display_event){ .type = MAIOS_DISPLAY_BUTTON, .x = x, .y = y,
                                                          .value = (uint32_t)mask, .pressed = pressed != 0 });
        }
        if (wheel && inside)
            push_event(app, (struct maios_display_event){ .type = MAIOS_DISPLAY_AXIS, .x = x, .y = y,
                                                          .value = (uint32_t)wheel });
    }
}

/* ---- Abrir e fechar -------------------------------------------------------------- */

int gui_app_launch(int window)
{
    static const char *const netsurf[] = { gui_netsurf_binary, "-f", "maios", "-w", "640", "-h", "400",
                                           "file:///apps/netsurf/share/netsurf/google-search.html" };
    static const char *const firefox[] = { gui_firefox_compositor, "/apps/firefox/firefox-bin" };
    app_t *app = app_of(window);
    int is_firefox = window == GUI_FIREFOX;
    for (uint32_t i = 0; i < app->width * app->height; ++i) app->frame[i] = 0;
    app->connected = app->presented = app->painted = app->has_cursor = app->cursor_changed = 0;
    app->damage_x1 = app->damage_y1 = 0;
    app->event_first = app->event_count = 0;
    app->pointer_x = app->pointer_y = -1;
    app->buttons = 0;
    app->started_at = scheduler_ticks();
    app->quit_at = 0;
    char directory[512];
    int known = ext4_pwd(directory, sizeof(directory));
    (void)ext4_chdir("/");
    int64_t pid = linux_launch(&(linux_launch_t){
        .arguments = is_firefox ? firefox : netsurf,
        .argument_count = is_firefox ? sizeof(firefox) / sizeof(firefox[0]) : sizeof(netsurf) / sizeof(netsurf[0]),
        .console = LINUX_CONSOLE_NONE, .owner = (uint8_t)app_owner(app) });
    if (known) (void)ext4_chdir(directory);
    if (pid < 0) {
        gui_app_error = is_firefox ? "N\343o foi poss\355vel abrir o Firefox" : "N\343o foi poss\355vel abrir o NetSurf";
        return 0;
    }
    app->pid = (uint32_t)pid;
    return 1;
}

void gui_app_quit(int window)
{
    app_t *app = app_of(window);
    if (!app->pid || app->quit_at) return;
    app->quit_at = scheduler_ticks() + QUIT_TICKS;
    push_event(app, (struct maios_display_event){ .type = MAIOS_DISPLAY_QUIT });
}

int gui_app_ended(void)
{
    for (app_t *app = apps; app < apps + APPS; ++app) {
        int status;
        if (!app->pid) continue;
        if (app->quit_at && scheduler_ticks() >= app->quit_at) linux_owner_kill(app_owner(app));
        if (!linux_launch_poll(app->pid, &status)) continue;
        linux_owner_kill(app_owner(app)); /* os processos que ele deixou */
        app->pid = 0;
        if (status && !app->presented)
            gui_app_error = app == apps ? "O NetSurf fechou sem abrir" : "O Firefox fechou sem abrir";
        return app_window(app);
    }
    return 0;
}

void gui_apps_quit(void)
{
    for (app_t *app = apps; app < apps + APPS; ++app) {
        int status;
        if (!app->pid) continue;
        gui_app_quit(app_window(app));
        if (!linux_launch_wait(app->pid, app->quit_at, &status)) {
            linux_owner_kill(app_owner(app));
            (void)linux_launch_wait(app->pid, UINT64_MAX, &status);
        }
        linux_owner_kill(app_owner(app));
        app->pid = 0;
    }
    gui_custom_cursor_active = 0;
}

/* ---- Tela ---------------------------------------------------------------------- */

/* Shown in the window until the program presents its first frame. Firefox takes
 * from tens of seconds to minutes; the stages are real (compositor running, first
 * frame) and the bar eases toward 95 %. */
static void splash(const app_t *app, int x, int y, int w, int h)
{
 int is_firefox = app != apps, cx = x + w / 2, cy = y + h / 2;
 uint64_t now = scheduler_ticks();
 theme_gradient(x, y, w, h, 0, 0x26222c, 0x17151b, 256);
 if (h >= 240) {
  theme_disk(cx, cy - 56, 64, 0xffffff, 18);
  theme_icon(is_firefox ? THEME_ICON_FIREFOX : THEME_ICON_NETSURF, cx - 48, cy - 104, 96);
 }
 const char *title = is_firefox ? "Abrindo o Firefox" : "Abrindo o NetSurf";
 theme_text(cx - theme_text_width(title, 24) / 2, cy + 20, title, 24, 0xffffff);
 unsigned int seconds = (unsigned int)((now - app->started_at) / 100u);
 char status[64];
 const char *stage = !app->connected ? "Iniciando" : "Carregando";
 size_t n = 0;
 while (stage[n]) { status[n] = stage[n]; ++n; }
 status[n++] = ' '; status[n++] = '\267'; status[n++] = ' ';
 char digits[8]; int d = 0; unsigned int v = seconds;
 do { digits[d++] = (char)('0' + v % 10); v /= 10; } while (v);
 while (d) status[n++] = digits[--d];
 status[n++] = ' '; status[n++] = 's'; status[n] = 0;
 theme_text(cx - theme_text_width(status, 14) / 2, cy + 56, status, 14, 0xc9c2cf);
 int permille = (int)(950u - 950u * 60u / (60u + seconds));
 if (!app->connected && permille > 150) permille = 150;
 int track_w = w > 400 ? 320 : w * 3 / 4, fill_w = track_w * permille / 1000;
 theme_fill(cx - track_w / 2, cy + 88, track_w, 8, 4, 0x3a3640, 256);
 if (fill_w > 8) theme_gradient(cx - track_w / 2, cy + 88, fill_w, 8, 4, 0xff8a3d, THEME_ACCENT, 256);
}

void gui_app_paint(int window, int x, int y, int w, int h)
{
    app_t *app = app_of(window);
    if (!app->presented) { splash(app, x, y, w, h); return; }
    tile_rect_t view;
    app_view(app, x, y, w, h, &view);
    app->painted = 1;
    app->damage_x1 = app->damage_y1 = 0;
    app_draw_region(app, &view, 0, 0, app->width, app->height);
}

/* The cursor image of the browser under the pointer, if it chose one. */
static void update_cursor(void)
{
    static const app_t *shown;
    app_t *over = 0;
    int under = gui_pointer_free() ? gui_window_at(gui_logical(gui_mouse_x), gui_logical(gui_mouse_y)) : 0;
    if (gui_is_app(under)) {
        app_t *app = app_of(under);
        tile_rect_t view;
        app_window_view(app, &view);
        if (app->has_cursor && gui_mouse_x >= view.x && gui_mouse_x < view.x + view.w &&
            gui_mouse_y >= view.y && gui_mouse_y < view.y + view.h) over = app;
    }
    if (over == shown && (!over || !over->cursor_changed)) return;
    gui_cursor_restore();
    scheduler_critical_enter();
    shown = over;
    gui_custom_cursor_active = over != 0;
    if (over) {
        over->cursor_changed = 0;
        gui_custom_cursor_hidden = over->cursor.width == 0;
        gui_custom_cursor_width = (int)over->cursor.width;
        gui_custom_cursor_height = (int)over->cursor.height;
        gui_custom_cursor_hot_x = over->cursor.hotspot_x;
        gui_custom_cursor_hot_y = over->cursor.hotspot_y;
        for (uint32_t i = 0; i < over->cursor.width * over->cursor.height; ++i)
            gui_custom_cursor[i] = over->cursor_pixels[i];
    }
    scheduler_critical_leave();
    gui_cursor_draw();
}

int gui_apps_refresh(void)
{
    static uint64_t splash_next;
    int covered = 0;
    update_cursor();
    for (app_t *app = apps; app < apps + APPS; ++app) {
        int window = app_window(app);
        if (!app->pid || !gui_window_shown(window)) continue;
        if (!app->presented) { /* 2 por segundo: a CPU é de quem está abrindo */
            if (scheduler_ticks() < splash_next) continue;
            splash_next = scheduler_ticks() + 50;
            covered = 1;
            continue;
        }
        if (!app->damage_x1) continue;
        if (!app->painted || !gui_window_uncovered(window, 1)) { covered = 1; continue; }
        tile_rect_t view;
        app_window_view(app, &view);
        scheduler_critical_enter();
        uint32_t x0 = app->damage_x0, y0 = app->damage_y0, x1 = app->damage_x1, y1 = app->damage_y1;
        app->damage_x1 = app->damage_y1 = 0;
        scheduler_critical_leave();
        gui_cursor_restore();
        app_draw_region(app, &view, x0, y0, x1, y1);
        gui_cursor_draw();
    }
    return covered;
}
