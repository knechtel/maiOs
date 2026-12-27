/* NetSurf e Firefox: tela compartilhada, eventos e abertura. */
#include "console.h"
#include "desktop_theme.h"
#include "gui.h"
#include "linux_elf.h"
#include "klock.h"
#include "memory.h"
#include "net.h"
#include "scheduler.h"
#include "system.h"

enum { NETSURF_WIDTH = 640, NETSURF_HEIGHT = 400 };

int gui_netsurf_active;
static int gui_firefox_task_owner = -1;
int gui_firefox_pending;

/* Firefox startup stages, for the progress screen. */
static volatile int gui_firefox_compositor_seen, gui_firefox_presented;
int gui_netsurf_maximized;
int gui_netsurf_x, gui_netsurf_y;
uint32_t gui_browser_frame_width = NETSURF_WIDTH;
uint32_t gui_browser_frame_height = NETSURF_HEIGHT;
static uint32_t gui_netsurf_framebuffer[MAIOS_FIREFOX_WIDTH * MAIOS_FIREFOX_HEIGHT];

struct gui_netsurf_mouse_event { uint32_t type, value, pressed; int32_t x, y; };
enum { GUI_NETSURF_MOUSE_QUEUE_SIZE = 128 };

static struct gui_netsurf_mouse_event gui_netsurf_mouse_events[GUI_NETSURF_MOUSE_QUEUE_SIZE];
static unsigned int gui_netsurf_mouse_head, gui_netsurf_mouse_count;

static void gui_netsurf_draw_bar(void);
static void gui_netsurf_render_region(int x0, int y0, int x1, int y1);
void gui_firefox_worker(void *argument);

void gui_netsurf_view_size(int *width, int *height)
{
    int available_height = (int)gui_height - gui_bar_physical();
    if (available_height < 1) available_height = 1;
    *width = gui_netsurf_maximized ? (int)gui_width : (int)gui_browser_frame_width;
    *height = gui_netsurf_maximized ? available_height : (int)gui_browser_frame_height;
    if (*width > (int)gui_width) *width = gui_width;
    if (*height > available_height) *height = available_height;
}

static void gui_netsurf_redraw_frame(void)
{
    gui_netsurf_render_region(0, 0, (int)gui_browser_frame_width, (int)gui_browser_frame_height);
}

void gui_netsurf_set_maximized(int maximized)
{
    maximized = !!maximized;
    if (gui_netsurf_maximized == maximized) return;
    gui_cursor_restore();
    gui_netsurf_maximized = maximized;
    gui_netsurf_x = gui_netsurf_y = -1;
    gui_netsurf_redraw_frame();
    gui_netsurf_draw_bar();
    gui_cursor_draw();
}

void gui_netsurf_mouse_push(uint32_t type, int x, int y,
                                   uint32_t value, uint32_t pressed)
{
 if(type==MAIOS_DISPLAY_POINTER&&gui_netsurf_mouse_count){
  unsigned int last=(gui_netsurf_mouse_head+gui_netsurf_mouse_count-1)%GUI_NETSURF_MOUSE_QUEUE_SIZE;
  if(gui_netsurf_mouse_events[last].type==MAIOS_DISPLAY_POINTER){
   gui_netsurf_mouse_events[last]=(struct gui_netsurf_mouse_event){type,value,pressed,x,y};
   return;
  }
 }
 if(gui_netsurf_mouse_count==GUI_NETSURF_MOUSE_QUEUE_SIZE)return;
 unsigned int slot=(gui_netsurf_mouse_head+gui_netsurf_mouse_count)%GUI_NETSURF_MOUSE_QUEUE_SIZE;
 gui_netsurf_mouse_events[slot]=(struct gui_netsurf_mouse_event){type,value,pressed,x,y};
 ++gui_netsurf_mouse_count;
}

static void gui_netsurf_draw_bar(void)
{
    gui_panel_background(0, gui_ui_width);
    if (gui_netsurf_active) gui_panel_button(8, 122, THEME_ICON_POWER, "Fechar", THEME_DANGER);
    else gui_panel_button(8, 122, THEME_ICON_GRID, "Iniciar", THEME_ACCENT);
    int control_x = gui_ui_width - 230;
    if (control_x < 140) control_x = 140;
    gui_panel_button(control_x, 142, -1, gui_netsurf_maximized ? "Restaurar" : "Maximizar", 0x4a4552);
    gui_clock_draw();
}

static void gui_netsurf_render_region(int x0, int y0, int x1, int y1)
{
    int width, height;
    gui_netsurf_view_size(&width, &height);
    int draw_x0 = x0 * width / gui_browser_frame_width;
    int draw_y0 = y0 * height / gui_browser_frame_height;
    int draw_x1 = (x1 * width + gui_browser_frame_width - 1) / gui_browser_frame_width;
    int draw_y1 = (y1 * height + gui_browser_frame_height - 1) / gui_browser_frame_height;
    if (draw_x1 > width) draw_x1 = width;
    if (draw_y1 > height) draw_y1 = height;
    int top = gui_bar_physical();
    for (int y = draw_y0; y < draw_y1; ++y) {
        unsigned int source_y = (unsigned int)y * gui_browser_frame_height / (unsigned int)height;
        for (int x = draw_x0; x < draw_x1; ++x) {
            unsigned int source_x = (unsigned int)x * gui_browser_frame_width / (unsigned int)width;
            gui_pixel(x, y + top, gui_netsurf_framebuffer[source_y * gui_browser_frame_width + source_x]);
        }
    }
}

int64_t maios_display_syscall(uint64_t number, uint64_t argument, uint64_t timeout)
{
    unsigned int task_id = task_current_id();
    if (!gui_netsurf_active ||
        (task_id != 0 && task_id != (unsigned int)gui_firefox_task_owner &&
         !task_is_linux_user())) return -38;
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
    if (number == MAIOS_SYS_DISPLAY_CURSOR) {
        struct maios_display_cursor cursor;
        if (!memory_copy_from_user(&cursor, argument, sizeof(cursor))) return -14;
        if (cursor.width > MAIOS_CURSOR_MAX || cursor.height > MAIOS_CURSOR_MAX ||
            (cursor.width && !cursor.height)) return -22;
        if (cursor.width && !memory_copy_from_user(gui_custom_cursor, cursor.pixels,
                (size_t)cursor.width * cursor.height * sizeof(uint32_t))) return -14;
        gui_cursor_restore();
        gui_custom_cursor_active = 1;
        gui_custom_cursor_hidden = cursor.width == 0;
        gui_custom_cursor_width = (int)cursor.width;
        gui_custom_cursor_height = (int)cursor.height;
        gui_custom_cursor_hot_x = cursor.hotspot_x;
        gui_custom_cursor_hot_y = cursor.hotspot_y;
        gui_cursor_draw();
        return 0;
    }
    if (gui_firefox_pending) gui_firefox_compositor_seen = 1;
    if (number == MAIOS_SYS_DISPLAY_PRESENT) {
        if (gui_firefox_pending && !gui_firefox_presented) {
            scheduler_critical_enter();
            gui_firefox_presented = 1; /* the splash stops; the frame replaces it */
            scheduler_critical_leave();
        }
        struct maios_display_update update;
        if (!memory_copy_from_user(&update, argument, sizeof(update))) return -14;
        if (update.x >= gui_browser_frame_width || update.y >= gui_browser_frame_height ||
            update.width > gui_browser_frame_width - update.x ||
            update.height > gui_browser_frame_height - update.y ||
            update.stride != gui_browser_frame_width * sizeof(uint32_t) ||
            update.pixels >= MAIOS_USER_LIMIT - (uint64_t)update.stride * gui_browser_frame_height)
            return -22;

        uint32_t line[MAIOS_FIREFOX_WIDTH];
        gui_cursor_restore();
        int result = 0;
        for (uint32_t row = update.y; row < update.y + update.height; ++row) {
            uint64_t start = update.pixels + (uint64_t)row * update.stride + 4u * update.x;
            if (!memory_copy_from_user(line, start, update.width * sizeof(*line))) {
                result = -14;
                break;
            }
            uint32_t *target = &gui_netsurf_framebuffer[row * gui_browser_frame_width + update.x];
            for (uint32_t col = 0; col < update.width; ++col)
                target[col] = line[col];
        }
        if (!result)
            gui_netsurf_render_region(update.x, update.y,
                                      update.x + update.width,
                                      update.y + update.height);
        gui_clock_draw();
        gui_cursor_draw();
        return result;
    }

    struct maios_display_event event = {0};
    uint64_t deadline = scheduler_ticks() + (timeout ? 1u : 0u);
    do {
        gui_mouse_poll();
        if (gui_netsurf_mouse_count) {
            struct gui_netsurf_mouse_event pending =
                gui_netsurf_mouse_events[gui_netsurf_mouse_head];
            gui_netsurf_mouse_head = (gui_netsurf_mouse_head + 1) % GUI_NETSURF_MOUSE_QUEUE_SIZE;
            --gui_netsurf_mouse_count;
            event.type = pending.type;
            event.value = pending.value;
            event.pressed = pending.pressed;
            event.x = pending.x;
            event.y = pending.y;
        } else {
            unsigned char key = (unsigned char)read_key_mode(0);
            if (key) {
                if (key == 0x8f) {
                    gui_netsurf_set_maximized(!gui_netsurf_maximized);
                    if (!timeout) return 0;
                    continue;
                }
                event.type = key == 0x8e ? MAIOS_DISPLAY_QUIT : MAIOS_DISPLAY_KEY;
                event.value = key;
            }
        }
        if (event.type)
            return memory_copy_to_user(argument, &event, sizeof(event)) ? 1 : -14;
        if (timeout && scheduler_ticks() < deadline)
            kernel_lock_wait_interrupt();
    } while (scheduler_ticks() < deadline);
    return 0;
}

const char gui_netsurf_binary[] = "/apps/netsurf/bin/nsfb";
int gui_netsurf_available;
const char gui_firefox_compositor[] = "/apps/firefox/bin/maios-wayland";
int gui_firefox_available;

void gui_netsurf_launch(void)
{
    if (background_ssh_running) {
        print("Use ssh-stop antes de abrir o NetSurf.\n");
        return;
    }
    if (!linux_session_begin()) {
        print("Outro programa Linux esta em execucao; aguarde ele terminar.\n");
        return;
    }
    linux_session_end();
    char invocation[] = "/apps/netsurf/bin/nsfb -f maios -w 640 -h 400 file:///apps/netsurf/share/netsurf/google-search.html";
    gui_cursor_restore();
    gui_fill_physical(0,0,(int)gui_width,(int)gui_height,0x00241c23);
    gui_browser_frame_width = NETSURF_WIDTH;
    gui_browser_frame_height = NETSURF_HEIGHT;
    gui_netsurf_maximized = 0;
    for (size_t i = 0; i < sizeof(gui_netsurf_framebuffer) / sizeof(gui_netsurf_framebuffer[0]); ++i)
        gui_netsurf_framebuffer[i] = 0;
    gui_netsurf_active = 1;
    gui_netsurf_draw_bar();
    gui_netsurf_x = gui_netsurf_y = -1;
    gui_netsurf_mouse_head = gui_netsurf_mouse_count = 0;
    run_linux_file(invocation, "Executavel do NetSurf nao encontrado.\n");
    gui_netsurf_active = 0;
    gui_custom_cursor_active = 0;
    gui_cursor_restore();
}

/* Progress screen shown in the browser area until Firefox presents its first
 * frame. Startup takes from tens of seconds to minutes; the stages are real
 * (compositor running, first frame) and the bar eases toward 95 %. */
static uint64_t gui_firefox_started_at, gui_firefox_splash_next;
static int gui_firefox_splash_layout = -1;

static uint32_t gui_lerp_color(uint32_t a, uint32_t b, int position, int length)
{
 if (length <= 0) return a;
 if (position < 0) position = 0;
 if (position > length) position = length;
 uint32_t out = 0;
 for (int shift = 0; shift <= 16; shift += 8) {
  int ca = (int)(a >> shift & 255u), cb = (int)(b >> shift & 255u);
  out |= (uint32_t)(ca + (cb - ca) * position / length) << shift;
 }
 return out;
}

static void gui_firefox_splash_area(int *x, int *y, int *w, int *h)
{
 int view_width, view_height;
 gui_netsurf_view_size(&view_width, &view_height);
 *x = 0; *y = GUI_BAR_HEIGHT;
 *w = gui_logical(view_width); *h = gui_logical(view_height);
}

void gui_firefox_splash(void)
{
 if (!gui_netsurf_active || !gui_firefox_pending || gui_firefox_presented) return;
 uint64_t now = scheduler_ticks();
 if (now < gui_firefox_splash_next) return;
 gui_firefox_splash_next = now + 10; /* 10 fps is plenty and leaves the CPU to Firefox */
 scheduler_critical_enter(); /* never interleave with the first PRESENT */
 if (gui_firefox_presented) { scheduler_critical_leave(); return; }
 gui_theme();
 gui_cursor_restore();
 int x, y, w, h;
 gui_firefox_splash_area(&x, &y, &w, &h);
 int cx = x + w / 2, cy = y + h / 2;
 if (gui_firefox_splash_layout != gui_netsurf_maximized) {
  gui_firefox_splash_layout = gui_netsurf_maximized;
  theme_gradient(x, y, w, h, 0, 0x26222c, 0x17151b, 256);
  theme_disk(cx, cy - 96, 64, 0xffffff, 18);
  theme_icon(THEME_ICON_FIREFOX, cx - 48, cy - 144, 96);
  const char *title = "Abrindo o Firefox";
  theme_text(cx - theme_text_width(title, 24) / 2, cy - 20, title, 24, 0xffffff);
  const char *hint = "A primeira abertura prepara o perfil e pode levar alguns minutos.";
  theme_text(cx - theme_text_width(hint, 13) / 2, cy + 104, hint, 13, 0x8d8694);
 }
 /* Stage text and elapsed time. */
 unsigned int seconds = (unsigned int)((now - gui_firefox_started_at) / 100u);
 char status[64];
 const char *stage = gui_firefox_compositor_seen ? "Carregando o Firefox" : "Iniciando o servidor gr\341fico";
 size_t n = 0;
 while (stage[n] && n < 40) { status[n] = stage[n]; ++n; }
 status[n++] = ' '; status[n++] = '\267'; status[n++] = ' ';
 char digits[8]; int d = 0; unsigned int v = seconds;
 do { digits[d++] = (char)('0' + v % 10); v /= 10; } while (v);
 while (d) status[n++] = digits[--d];
 status[n++] = ' '; status[n++] = 's'; status[n] = 0;
 /* Repaint the text band with the background gradient at that height. */
 uint32_t band_top = gui_lerp_color(0x26222c, 0x17151b, cy + 20 - y, h);
 uint32_t band_bottom = gui_lerp_color(0x26222c, 0x17151b, cy + 46 - y, h);
 theme_gradient(cx - 220, cy + 20, 440, 26, 0, band_top, band_bottom, 256);
 theme_text(cx - theme_text_width(status, 14) / 2, cy + 22, status, 14, 0xc9c2cf);
 /* Progress: eases toward 95 % (about 60 % after 60 s), split by stage. */
 int permille = (int)(950u - 950u * 60u / (60u + seconds));
 if (!gui_firefox_compositor_seen && permille > 150) permille = 150;
 int track_w = 320, fill_w = track_w * permille / 1000;
 theme_fill(cx - track_w / 2, cy + 60, track_w, 8, 4, 0x3a3640, 256);
 if (fill_w > 8) theme_gradient(cx - track_w / 2, cy + 60, fill_w, 8, 4, 0xff8a3d, THEME_ACCENT, 256);
 /* A highlight sweeping along the filled part shows it is alive. */
 if (fill_w > 40) {
  int left = cx - track_w / 2, glow = left + (int)(now * 3u % (uint64_t)(fill_w - 40));
  theme_fill(glow, cy + 60, 40, 8, 4, 0xffffff, 70);
 }
 gui_cursor_draw();
 scheduler_critical_leave();
}

void gui_firefox_launch(void)
{
    if (background_ssh_running) {
        print("Use ssh-stop antes de abrir o Firefox.\n");
        return;
    }
    if (!linux_session_begin()) {
        print("Outro programa Linux esta em execucao; aguarde ele terminar.\n");
        return;
    }
    linux_session_end();
    gui_cursor_restore();
    gui_fill_physical(0,0,(int)gui_width,(int)gui_height,0x00241c23);
    gui_browser_frame_width = MAIOS_FIREFOX_WIDTH;
    gui_browser_frame_height = MAIOS_FIREFOX_HEIGHT;
    gui_netsurf_maximized = 0;
    for (size_t i = 0; i < sizeof(gui_netsurf_framebuffer) / sizeof(gui_netsurf_framebuffer[0]); ++i)
        gui_netsurf_framebuffer[i] = 0;
    gui_netsurf_active = 1;
    gui_firefox_pending = 1;
    gui_firefox_compositor_seen = gui_firefox_presented = 0;
    gui_firefox_started_at = scheduler_ticks();
    gui_firefox_splash_next = 0;
    gui_firefox_splash_layout = -1;
    gui_netsurf_draw_bar();
    gui_firefox_splash();
    gui_netsurf_x = gui_netsurf_y = -1;
    gui_netsurf_mouse_head = gui_netsurf_mouse_count = 0;
    extern void gui_firefox_worker(void *argument);
    if (task_create(gui_firefox_worker, 0) < 0) {
        gui_firefox_pending = 0;
        gui_netsurf_active = 0;
    gui_custom_cursor_active = 0;
        print("Nao foi possivel criar a tarefa do Firefox.\n");
        gui_cursor_restore();
    }
}

void gui_firefox_worker(void *argument)
{
    (void)argument;
    gui_firefox_task_owner = (int)task_current_id();
    char invocation[] = "/apps/firefox/bin/maios-wayland /apps/firefox/firefox-bin";
    run_linux_file(invocation, "Compositor Wayland ou Firefox nao instalado.\n");
    gui_firefox_task_owner = -1;
    gui_firefox_pending = 0;
    gui_netsurf_active = 0;
    gui_custom_cursor_active = 0;
    gui_netsurf_draw_bar();
    gui_cursor_restore();
}
