/* Área de trabalho: estado e funções compartilhados pelos arquivos gui_*.c e desktop.c. */
#ifndef MAIOS_GUI_H
#define MAIOS_GUI_H

#include <stddef.h>
#include <stdint.h>
#include "console.h"
#include "ext4.h"
#include "gui_config.h"
#include "gui_tiling.h"
#include "maios_display.h"
#include "shell.h"

/* Window ids: 1-5 are the built-in windows; 6 and 7 only launch NetSurf and
 * Firefox; 1 and 8-16 are the terminals. */
enum { GUI_WINDOWS = 17, GUI_TERMINALS = 10 };

/* Taskbar along the top edge; windows and the browser view live below it. */
enum { GUI_BAR_HEIGHT = 32 };

/* macOS-like dock along the bottom edge (logical units). */
enum {
 GUI_DOCK_BASE = 48, GUI_DOCK_GROW = 26, GUI_DOCK_RANGE = 120, GUI_DOCK_GAP = 10,
 GUI_DOCK_PAD = 12, GUI_DOCK_PANEL = 66, GUI_DOCK_MARGIN = 8, GUI_DOCK_SEPARATOR = 14,
 GUI_DOCK_RESERVE = GUI_DOCK_PANEL + GUI_DOCK_MARGIN + 6, GUI_DOCK_MAX_ITEMS = 8
};

typedef struct {
 uint8_t open, started, color, sgr_fg, sgr_bg, sgr_bold, sgr_reverse, cursor_visible;
 uint16_t saved_x, saved_y;
 size_t cols, rows, cursor_x, cursor_y, scroll_top, scroll_bottom, command_length;
 uint16_t cells[TERM_MAX_COLS * TERM_MAX_ROWS];
 char command[INPUT_SIZE];
 char cwd[512];
} gui_terminal_t;

/* Histórico do terminal gráfico (compartilhado entre as janelas): seta para
 * cima volta ao comando anterior, seta para baixo avança até a linha vazia. */
#define GUI_HISTORY 32u
#define GUI_FILES_CAPACITY 128
#define GUI_EDITOR_CAPACITY 8192

enum {
 GUI_BROWSER_SLASH_RIGHT = 46, /* from the right edge */
 GUI_BROWSER_SLASH_Y = 40,
 GUI_BROWSER_SLASH_WIDTH = 36,
 GUI_BROWSER_SLASH_HEIGHT = 20
};

/* gui_draw.c */
extern uint32_t *gui_fb;
extern uint8_t gui_desktop_active;
extern uint32_t gui_pitch, gui_width, gui_height;
extern int gui_ui_scale, gui_ui_width, gui_ui_height;
extern uint32_t gui_custom_cursor[MAIOS_CURSOR_MAX * MAIOS_CURSOR_MAX];
extern int gui_custom_cursor_active, gui_custom_cursor_hidden;
extern int gui_custom_cursor_width, gui_custom_cursor_height;
extern int gui_custom_cursor_hot_x, gui_custom_cursor_hot_y;
extern int gui_clock_12h;
void gui_fill_physical(int x,int y,int w,int h,uint32_t c);
void gui_cursor_restore(void);
void gui_cursor_draw(void);
void gui_theme(void);
int gui_bar_physical(void);
int gui_offscreen_begin(void);
void gui_offscreen_end(int top,int bottom);
void gui_char(int x,int y,char ch,uint32_t c,int scale);
void gui_text(int x,int y,const char*s,uint32_t c,int z);
void gui_panel_background(int x,int w);
void gui_panel_button(int x,int w,int icon,const char *label,uint32_t color);
void gui_clock_draw(void);

/* gui_mouse.c */
extern int gui_mouse_x, gui_mouse_y, gui_mouse_buttons;
extern int gui_mouse_available;
void gui_mouse_init(void);
int gui_mouse_poll(void);
void maios_busy_pump(void);

/* desktop.c */
extern int gui_minimized[GUI_WINDOWS];
/* Windows of each workspace, from the least to the most recently focused; the
 * last one has the keyboard. Minimized and closed windows are in none. */
extern int gui_stacks[TILE_WORKSPACES + 1][GUI_WINDOWS], gui_stack_counts[TILE_WORKSPACES + 1];
extern int gui_workspace;
#define gui_stack gui_stacks[gui_workspace]
#define gui_stack_count gui_stack_counts[gui_workspace]
extern gui_config_t gui_config;
extern int gui_config_changed; /* the editor saved the configuration file */
extern int gui_resizing;       /* a border is being dragged: grids keep their size */
extern int gui_terminal_painting;
void gui_window_bounds(int window,int *x,int *y,int *w,int *h);
void gui_terminal_bounds(int *x, int *y, int *w, int *h);
/* Where the content is drawn. Every window lays it out for a 32-unit title bar;
 * without one the origin moves up so that it starts at the window's edge. */
void gui_content_bounds(int window,int *x,int *y,int *w,int *h);
int gui_window_header(int window);
int gui_window_shown(int window);
int gui_window_exists(int window); /* open: on any workspace or minimized */
int gui_draw_order(int *order);    /* shown windows, back to front */
int gui_dock_visible(void);
int gui_rects_overlap(int ax,int ay,int aw,int ah,int bx,int by,int bw,int bh);
void gui_draw(int menu,int window);
void win_desktop(void);

/* gui_dock.c */
void gui_dock_draw(int window);
void gui_dock_refresh(int menu, int window);
int gui_dock_hit(int window, int x, int y);
int gui_dock_hover_key(int window);

/* gui_terminal.c */
extern uint8_t gui_terminal_active;
extern const int gui_terminal_ids[GUI_TERMINALS];
extern gui_terminal_t gui_terminals[GUI_TERMINALS];
extern int gui_terminal_current;
extern char gui_command[INPUT_SIZE];
extern size_t gui_command_length;
extern char gui_history[GUI_HISTORY][INPUT_SIZE];
extern size_t gui_history_count, gui_history_position;
extern const uint32_t gui_terminal_background;
extern uint8_t gui_terminal_started;
int gui_terminal_slot(int window);
int gui_is_terminal(int window);
int gui_terminal_window(void);
void gui_terminal_sync_size(void);
void gui_terminal_flush(int force);
void gui_console_char(char c);
void gui_terminal_prompt(void);
void gui_history_add(void);
void gui_history_move(int direction);
void gui_terminal_begin(void);
void gui_terminal_close(void);
void gui_terminal_switch(int slot);
void gui_terminal_paint_saved(int window);
/* Text selected with the mouse in the live terminal. */
int gui_terminal_drawable(void);
int gui_terminal_select_start(void);  /* 1: the pointer is on the text */
int gui_terminal_select_update(void); /* 1: the selection changed */
void gui_terminal_pointer(void);      /* the same while a program blocks the desktop */
void gui_terminal_copy(void);
void gui_terminal_paste(void);        /* into the command line */

/* gui_files.c */
extern int gui_editor_return_window;
extern ext4_entry_t gui_files_entries[GUI_FILES_CAPACITY];
extern char gui_files_path[512];
extern int gui_files_count, gui_files_selected, gui_files_scroll;
extern char gui_editor_text[GUI_EDITOR_CAPACITY], gui_editor_name[64];
extern size_t gui_editor_length;
extern int gui_editor_dirty, gui_editor_new, gui_editor_ask_close;
extern const char *gui_editor_status;
void gui_files_refresh(const char *destination);
void gui_files_select(int delta);
int gui_files_rows(int h);
enum { GUI_FILES_SIDEBAR = 128 };
int gui_files_sidebar(int w);
void gui_files_open_selected(void);
int gui_editor_open(int create,const char *path,const char *name);
int gui_editor_close(void);
void gui_editor_draw(int x,int y,int w,int h);
void gui_editor_key(char key);
int gui_editor_select_start(int x,int y);
int gui_editor_select_update(int x,int y);
void gui_editor_fill(const char *text);
void gui_files_draw(int x,int y,int w,int h,int header);

/* gui_apps.c */
extern int gui_netsurf_active;
extern int gui_firefox_pending;
extern int gui_netsurf_maximized;
extern int gui_netsurf_x, gui_netsurf_y;
extern uint32_t gui_browser_frame_width;
extern uint32_t gui_browser_frame_height;
extern const char gui_netsurf_binary[];
extern int gui_netsurf_available;
extern const char gui_firefox_compositor[];
extern int gui_firefox_available;
void gui_netsurf_view_size(int *width, int *height);
void gui_netsurf_set_maximized(int maximized);
void gui_netsurf_mouse_push(uint32_t type, int x, int y, uint32_t value, uint32_t pressed);
void gui_netsurf_launch(void);
void gui_firefox_splash(void);
void gui_firefox_launch(void);

/* gui_browser.c */
extern char gui_browser_url[256];
extern char gui_browser_response[16385];
extern char gui_browser_text[16385];
extern size_t gui_browser_length, gui_browser_scroll;
extern const char *gui_browser_status;
void gui_browser_fetch(void);
void gui_browser_draw(int x,int y,int w,int h);
void gui_browser_key(char key);
int gui_browser_select_start(int x,int y);
int gui_browser_select_update(int x,int y);

/* login.c */
void text_login(int *setup);
void graphical_login(int *setup);

static inline void gui_pixel(int x,int y,uint32_t c){if(gui_fb&&x>=0&&y>=0&&(uint32_t)x<gui_width&&(uint32_t)y<gui_height)*(volatile uint32_t*)((uintptr_t)gui_fb+(uint32_t)y*gui_pitch+(uint32_t)x*4)=c;}

static inline int gui_logical(int physical){return gui_ui_scale?physical*100/gui_ui_scale:physical;}

static inline int gui_scaled(int logical){return logical*gui_ui_scale/100;}

#endif
