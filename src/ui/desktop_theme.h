#ifndef MAIOS_DESKTOP_THEME_H
#define MAIOS_DESKTOP_THEME_H

#include <stdint.h>

/* Anti-aliased drawing for the kernel desktop.
 * Opacity is 0..256. Colors are 0xRRGGBB. */

#define THEME_ACCENT 0xe95420u        /* orange, as on the login screen */
#define THEME_ACCENT_DARK 0xc7431au
#define THEME_TEXT 0x2b2b2bu
#define THEME_TEXT_MUTED 0x6e6a73u
#define THEME_WINDOW 0xfafafau
#define THEME_WINDOW_ALT 0xf0eef2u
#define THEME_HEADER 0xebe9eeu
#define THEME_SELECTION 0xf6d3c3u
#define THEME_PANEL 0x1c1a20u
#define THEME_DANGER 0xd9442eu

enum {
    THEME_ICON_FOLDER, THEME_ICON_FILE, THEME_ICON_TERMINAL, THEME_ICON_EDITOR,
    THEME_ICON_INFO, THEME_ICON_GLOBE, THEME_ICON_FIREFOX, THEME_ICON_NETSURF,
    THEME_ICON_CLOSE, THEME_ICON_POWER, THEME_ICON_HOME, THEME_ICON_BACK, THEME_ICON_GRID
};

void theme_init(uint32_t *framebuffer, unsigned int pitch_bytes, int width, int height);
/* Everything below takes logical coordinates; percent maps them to pixels
 * (150: a 1920x1080 screen is drawn as a crisp 1280x720 layout). */
void theme_set_scale(int percent);
/* Limits all drawing to a box, until theme_clip_none or theme_init. */
void theme_clip(int x, int y, int w, int h);
void theme_clip_none(void);
void theme_wallpaper(int x, int y, int w, int h);
void theme_fill(int x, int y, int w, int h, int radius, uint32_t color, unsigned int opacity);
void theme_gradient(int x, int y, int w, int h, int radius, uint32_t top, uint32_t bottom,
                    unsigned int opacity);
void theme_outline(int x, int y, int w, int h, int radius, uint32_t color, unsigned int opacity);
void theme_shadow(int x, int y, int w, int h, int radius, int blur, unsigned int opacity);
void theme_disk(int cx, int cy, int radius, uint32_t color, unsigned int opacity);
void theme_line(int x1, int y1, int x2, int y2, int thickness, uint32_t color);
/* Proportional DejaVu Sans; y is the top of a line box size_px * 1.25 tall.
 * Returns the advance in pixels. */
int theme_text(int x, int y, const char *text, int size_px, uint32_t color);
int theme_text_width(const char *text, int size_px);
/* DejaVu Sans Mono glyph centered in a cell (terminal, editor). */
void theme_mono_char(int x, int y, unsigned char c, int cell_w, int cell_h, uint32_t color);
void theme_icon(int kind, int x, int y, int size);
/* Same glyph in physical pixels, for grids that must tile without gaps. */
void theme_mono_char_px(int x, int y, unsigned char c, int cell_w, int cell_h, uint32_t color);

#endif
