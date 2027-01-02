/* Dock na borda inferior. */
#include "console.h"
#include "desktop_theme.h"
#include "gui.h"

typedef struct { int target, icon, separator; const char *label; } gui_dock_item_t;
typedef struct {
 int count, hovered, panel_x, panel_y, panel_w;
 int left[GUI_DOCK_MAX_ITEMS], size[GUI_DOCK_MAX_ITEMS];
 gui_dock_item_t items[GUI_DOCK_MAX_ITEMS];
} gui_dock_layout_t;

static int gui_dock_running(int target, int window)
{
 (void)window;
 if (target == 1) {
  for (int i = 0; i < GUI_TERMINALS; ++i) if (gui_terminal_console(i)->open) return 1;
  return 0;
 }
 switch (target) {
 case 2: case 3: case 4: case 5: return gui_window_exists(target);
 case 6: case 7: return gui_app_running(target);
 default: return 0;
 }
}

static void gui_dock_add(gui_dock_layout_t *dock, int target, int icon, const char *label, int separator)
{
 if (dock->count == GUI_DOCK_MAX_ITEMS) return;
 dock->items[dock->count++] = (gui_dock_item_t){target, icon, separator, label};
}

/* Icons grow near the pointer (quadratic falloff) and the panel widens with them. */
static void gui_dock_layout(gui_dock_layout_t *dock, int window, int mouse_x, int mouse_y)
{
 dock->count = 0;
 dock->hovered = -1;
 gui_dock_add(dock, 1, THEME_ICON_TERMINAL, "Terminal", 0);
 gui_dock_add(dock, 2, THEME_ICON_FOLDER, "Arquivos", 0);
 gui_dock_add(dock, 5, THEME_ICON_GLOBE, "Navegador HTTP", 0);
 if (gui_netsurf_available) gui_dock_add(dock, 6, THEME_ICON_NETSURF, "NetSurf", 0);
 if (gui_firefox_available) gui_dock_add(dock, 7, THEME_ICON_FIREFOX, "Firefox", 0);
 int trailing = 1;
 (void)window;
 if (gui_window_exists(4)) { gui_dock_add(dock, 4, THEME_ICON_EDITOR, "Editor de texto", 1); trailing = 0; }
 gui_dock_add(dock, 3, THEME_ICON_INFO, "Sobre o maiOS", trailing);

 int separators = 0;
 for (int i = 0; i < dock->count; ++i) separators += dock->items[i].separator;
 int base_total = dock->count * GUI_DOCK_BASE + (dock->count - 1) * GUI_DOCK_GAP +
                  separators * GUI_DOCK_SEPARATOR;
 dock->panel_y = gui_ui_height - GUI_DOCK_MARGIN - GUI_DOCK_PANEL;
 int hovering = mouse_y >= dock->panel_y - GUI_DOCK_GROW - 8 && mouse_y < gui_ui_height &&
                mouse_x >= gui_ui_width / 2 - base_total / 2 - GUI_DOCK_RANGE / 2 &&
                mouse_x < gui_ui_width / 2 + base_total / 2 + GUI_DOCK_RANGE / 2;
 int cursor = gui_ui_width / 2 - base_total / 2, total = 0;
 for (int i = 0; i < dock->count; ++i) {
  if (dock->items[i].separator) cursor += GUI_DOCK_SEPARATOR;
  int center = cursor + GUI_DOCK_BASE / 2, distance = mouse_x > center ? mouse_x - center : center - mouse_x;
  int grow = hovering && distance < GUI_DOCK_RANGE ?
             GUI_DOCK_GROW * (GUI_DOCK_RANGE - distance) * (GUI_DOCK_RANGE - distance) /
             (GUI_DOCK_RANGE * GUI_DOCK_RANGE) : 0;
  dock->size[i] = GUI_DOCK_BASE + grow;
  total += dock->size[i];
  cursor += GUI_DOCK_BASE + GUI_DOCK_GAP;
 }
 total += (dock->count - 1) * GUI_DOCK_GAP + separators * GUI_DOCK_SEPARATOR;
 int left = gui_ui_width / 2 - total / 2;
 dock->panel_x = left - GUI_DOCK_PAD;
 dock->panel_w = total + 2 * GUI_DOCK_PAD;
 int bottom = dock->panel_y + GUI_DOCK_PANEL - 9;
 for (int i = 0; i < dock->count; ++i) {
  if (dock->items[i].separator) left += GUI_DOCK_SEPARATOR;
  dock->left[i] = left;
  if (hovering && mouse_x >= left - GUI_DOCK_GAP / 2 && mouse_x < left + dock->size[i] + GUI_DOCK_GAP / 2 &&
      mouse_y >= bottom - dock->size[i] && mouse_y < gui_ui_height)
   dock->hovered = i;
  left += dock->size[i] + GUI_DOCK_GAP;
 }
}

/* Top of the area the dock may paint (magnified icons and the name label). */
static int gui_dock_band_top(void)
{
 return gui_ui_height - GUI_DOCK_MARGIN - GUI_DOCK_PANEL - GUI_DOCK_GROW - 44;
}

void gui_dock_draw(int window)
{
 if (!gui_dock_visible()) return;
 gui_dock_layout_t dock;
 gui_dock_layout(&dock, window, gui_logical(gui_mouse_x), gui_logical(gui_mouse_y));
 theme_shadow(dock.panel_x, dock.panel_y, dock.panel_w, GUI_DOCK_PANEL, 20, 18, 120);
 theme_fill(dock.panel_x, dock.panel_y, dock.panel_w, GUI_DOCK_PANEL, 20, 0x2a2730, 200);
 theme_outline(dock.panel_x, dock.panel_y, dock.panel_w, GUI_DOCK_PANEL, 20, 0xffffff, 40);
 int bottom = dock.panel_y + GUI_DOCK_PANEL - 9;
 for (int i = 0; i < dock.count; ++i) {
  if (dock.items[i].separator)
   theme_fill(dock.left[i] - GUI_DOCK_SEPARATOR / 2 - GUI_DOCK_GAP / 2, dock.panel_y + 14, 1,
              GUI_DOCK_PANEL - 28, 0, 0xffffff, 60);
  theme_icon(dock.items[i].icon, dock.left[i], bottom - dock.size[i], dock.size[i]);
  if (gui_dock_running(dock.items[i].target, window))
   theme_disk(dock.left[i] + dock.size[i] / 2, dock.panel_y + GUI_DOCK_PANEL - 4, 2, 0xffffff, 230);
 }
 if (dock.hovered >= 0) {
  int i = dock.hovered, text_w = theme_text_width(dock.items[i].label, 13);
  int box_x = dock.left[i] + dock.size[i] / 2 - text_w / 2 - 10;
  int box_y = bottom - dock.size[i] - 36;
  theme_fill(box_x, box_y, text_w + 20, 26, 8, 0x2a2730, 235);
  theme_text(box_x + 10, box_y + 4, dock.items[i].label, 13, 0xffffff);
 }
}

/* Redraws only the dock band, unless a window reaches into it. */
void gui_dock_refresh(int menu, int window)
{
 if (!gui_dock_visible()) return;
 int band_top = gui_dock_band_top();
 for (int i = 0; i < gui_stack_count; ++i) {
  int wx, wy, ww, wh;
  gui_window_bounds(gui_stack[i], &wx, &wy, &ww, &wh);
  if (wy + wh > band_top) { gui_cursor_restore(); gui_draw(menu, window); return; }
 }
 gui_cursor_restore();
 int offscreen = gui_offscreen_begin();
 theme_wallpaper(0, band_top, gui_ui_width, gui_ui_height - band_top);
 gui_dock_draw(window);
 if (offscreen) gui_offscreen_end(gui_scaled(band_top), (int)gui_height);
 gui_cursor_draw();
}

int gui_dock_hit(int window, int x, int y)
{
 if (!gui_dock_visible()) return -1;
 gui_dock_layout_t dock;
 gui_dock_layout(&dock, window, x, y);
 return dock.hovered >= 0 ? dock.items[dock.hovered].target : -1;
}

/* Hover key: changes whenever the magnification would look different. */
int gui_dock_hover_key(int window)
{
 int x = gui_logical(gui_mouse_x), y = gui_logical(gui_mouse_y);
 if (!gui_dock_visible() || y < gui_dock_band_top()) return -1;
 gui_dock_layout_t dock;
 gui_dock_layout(&dock, window, x, y);
 if (x < dock.panel_x - GUI_DOCK_RANGE || x > dock.panel_x + dock.panel_w + GUI_DOCK_RANGE) return -1;
 return (x / 3) * 64 + dock.hovered + 1;
}
