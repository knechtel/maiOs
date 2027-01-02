#include <stddef.h>
#include <stdint.h>
#include "desktop_theme.h"

/* DejaVu Sans (from the login screen) and DejaVu Sans Mono, 24 px em glyphs
 * of 1 advance byte + 24x30 alpha, baseline at row 23. */
extern const unsigned char login_font[];
__asm__(".pushsection .rodata\n"
        "theme_mono_font:\n"
        ".incbin \"assets/ui-mono-font.bin\"\n"
        ".popsection");
extern const unsigned char theme_mono_font[];

enum { GLYPH_BYTES = 721, SOURCE_EM = 24, SOURCE_H = 30 };
enum { WALL_MAX_W = 1920, WALL_MAX_H = 1200 };

static uint32_t *pixels;
static unsigned int stride;
static int width, height;
static uint32_t wall[WALL_MAX_W * WALL_MAX_H];
static int wall_cached;
static int ui_scale = 100; /* logical -> physical, in percent */
static int clip_x, clip_y, clip_w, clip_h; /* drawing area, in physical pixels */

static int min(int a, int b) { return a < b ? a : b; }
static int max(int a, int b) { return a > b ? a : b; }
static int clamp(int n, int low, int high) { return min(high, max(low, n)); }
static int abs_diff(int a, int b) { return a > b ? a - b : b - a; }

static uint32_t blend(uint32_t a, uint32_t b, unsigned int opacity)
{
    unsigned int inverse = 256 - opacity;
    uint32_t rb = ((a & 0xff00ff) * inverse + (b & 0xff00ff) * opacity) >> 8;
    uint32_t g = ((a & 0x00ff00) * inverse + (b & 0x00ff00) * opacity) >> 8;
    return (rb & 0xff00ff) | (g & 0x00ff00);
}

static void point(int x, int y, uint32_t color, unsigned int opacity)
{
    if ((unsigned int)(x - clip_x) >= (unsigned int)clip_w ||
        (unsigned int)(y - clip_y) >= (unsigned int)clip_h || !opacity) return;
    volatile uint32_t *pixel = pixels + (size_t)y * stride + x;
    *pixel = opacity >= 256 ? color : blend(*pixel, color, opacity);
}

static unsigned int isqrt(unsigned int value)
{
    unsigned int result = 0, bit = 1u << 30;
    while (bit > value) bit >>= 2;
    while (bit) {
        if (value >= result + bit) { value -= result + bit; result = (result >> 1) + bit; }
        else result >>= 1;
        bit >>= 2;
    }
    return result;
}

/* Same artwork as the login screen: u, v normalized to 0..1024. */
static uint32_t wallpaper(int u, int v)
{
    uint32_t color = blend(0x290730, 0x80064d, (unsigned int)(u + v / 2) / 6);
    int dx = u - 1090, dy = v - 430;
    int glow = max(0, 250 - (dx * dx + dy * dy * 2) / 910);
    color = blend(color, 0xf43c18, (unsigned int)glow);
    dx = u + 40;
    dy = v - 1080;
    glow = max(0, 236 - (dx * dx + dy * dy) / 720);
    color = blend(color, 0xdd2827, (unsigned int)glow);
    int reversed = 1024 - u;
    int curve = 325 + reversed * reversed / 1330;
    color = blend(color, 0xf04b17, (unsigned int)(clamp(v - curve + 2, 0, 4) * max(0, u - 490) / 20));
    color = blend(color, 0xc82b48, (unsigned int)(clamp(v - 472 - u * 3 / 5, 0, 4) * (1024 - u) / 84));
    color = blend(color, 0x64104d, (unsigned int)(clamp(v - 978 + u / 3, 0, 4) * u / 40));
    return color;
}

static uint32_t wallpaper_at(int x, int y)
{
    if (wall_cached) return wall[y * width + x];
    return wallpaper(x * 1024 / width, y * 1024 / height);
}

void theme_init(uint32_t *framebuffer, unsigned int pitch_bytes, int w, int h)
{
    int resized = w != width || h != height;
    pixels = framebuffer;
    stride = pitch_bytes / 4u;
    width = w;
    height = h;
    theme_clip_none();
    if (!resized && wall_cached) return;
    wall_cached = 0;
    if (w > WALL_MAX_W || h > WALL_MAX_H) return;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) wall[y * w + x] = wallpaper(x * 1024 / w, y * 1024 / h);
    wall_cached = 1;
}

static void p_wallpaper(int x, int y, int w, int h)
{
    int right = min(clip_x + clip_w, x + w), bottom = min(clip_y + clip_h, y + h);
    for (int row = max(clip_y, y); row < bottom; ++row) {
        volatile uint32_t *line = pixels + (size_t)row * stride;
        for (int col = max(clip_x, x); col < right; ++col) line[col] = wallpaper_at(col, row);
    }
}

/* Coverage (0..256) of pixel (i, j) by a w x h box with corner radius r,
 * sampled at sixteenths of a pixel with a one-pixel soft rim. */
static unsigned int box_coverage(int i, int j, int w, int h, int r)
{
    if (i < 0 || j < 0 || i >= w || j >= h) return 0;
    r = min(r, min(w, h) / 2);
    if (r <= 0) return 256;
    int sx = i * 16 + 8, sy = j * 16 + 8, r16 = r * 16;
    int dx = sx < r16 ? r16 - sx : sx > w * 16 - r16 ? sx - (w * 16 - r16) : 0;
    int dy = sy < r16 ? r16 - sy : sy > h * 16 - r16 ? sy - (h * 16 - r16) : 0;
    if (!dx || !dy) return 256;
    int distance = (int)isqrt((unsigned int)(dx * dx + dy * dy));
    if (distance <= r16 - 8) return 256;
    if (distance >= r16 + 8) return 0;
    return (unsigned int)((r16 + 8 - distance) * 16);
}

static void p_gradient(int x, int y, int w, int h, int radius, uint32_t top, uint32_t bottom,
                    unsigned int opacity)
{
    for (int j = 0; j < h; ++j) {
        uint32_t color = top == bottom ? top : blend(top, bottom, (unsigned int)(j * 256 / max(1, h - 1)));
        int corner_row = j < radius || j >= h - radius;
        for (int i = 0; i < w; ++i) {
            unsigned int coverage = corner_row ? box_coverage(i, j, w, h, radius) : 256;
            if (coverage) point(x + i, y + j, color, opacity * coverage / 256);
        }
    }
}

static void p_fill(int x, int y, int w, int h, int radius, uint32_t color, unsigned int opacity)
{
    p_gradient(x, y, w, h, radius, color, color, opacity);
}

static void p_outline(int x, int y, int w, int h, int radius, uint32_t color, unsigned int opacity)
{
    for (int j = 0; j < h; ++j) for (int i = 0; i < w; ++i) {
        if (i > radius && i < w - radius - 1 && j > 0 && j < h - 1) continue;
        if (j > radius && j < h - radius - 1 && i > 0 && i < w - 1) continue;
        unsigned int outer = box_coverage(i, j, w, h, radius);
        unsigned int inner = box_coverage(i - 1, j - 1, w - 2, h - 2, radius - 1);
        if (outer > inner) point(x + i, y + j, color, opacity * (outer - inner) / 256);
    }
}

/* Soft drop shadow outside a rounded box, offset slightly downward. */
static void p_shadow(int x, int y, int w, int h, int radius, int blur, unsigned int opacity)
{
    y += blur / 3;
    int half_w = w * 8, half_h = h * 8, r16 = radius * 16, blur16 = max(16, blur * 16);
    int cx = x * 16 + half_w, cy = y * 16 + half_h;
    for (int j = y - blur; j < y + h + blur; ++j) {
        for (int i = x - blur; i < x + w + blur; ++i) {
            if (i >= x + radius && i < x + w - radius && j >= y + radius && j < y + h - radius)
                continue; /* hidden under the box */
            int qx = max(0, abs_diff(i * 16 + 8, cx) - (half_w - r16));
            int qy = max(0, abs_diff(j * 16 + 8, cy) - (half_h - r16));
            int distance = (int)isqrt((unsigned int)(qx * qx + qy * qy)) - r16;
            if (distance >= blur16) continue;
            if (distance < 0) distance = 0;
            int fade = blur16 - distance;
            point(i, j, 0x000000, (unsigned int)((long)opacity * fade / blur16 * fade / blur16));
        }
    }
}

static void p_disk(int cx, int cy, int radius, uint32_t color, unsigned int opacity)
{
    p_fill(cx - radius, cy - radius, radius * 2, radius * 2, radius, color, opacity);
}

static void p_line(int x1, int y1, int x2, int y2, int thickness, uint32_t color)
{
    int pad = thickness + 1;
    int left = min(x1, x2) - pad, right = max(x1, x2) + pad;
    int top = min(y1, y2) - pad, bottom = max(y1, y2) + pad;
    int dx = (x2 - x1) * 16, dy = (y2 - y1) * 16, length = dx * dx + dy * dy;
    int radius = thickness * 8;
    for (int j = top; j <= bottom; ++j) for (int i = left; i <= right; ++i) {
        int px = (i - x1) * 16 + 8, py = (j - y1) * 16 + 8;
        long projection = (long)px * dx + (long)py * dy;
        long t = length ? clamp((int)(projection * 256 / length), 0, 256) : 0;
        int ux = px - (int)(dx * t / 256), uy = py - (int)(dy * t / 256);
        int distance = (int)isqrt((unsigned int)(ux * ux + uy * uy));
        if (distance >= radius + 8) continue;
        unsigned int coverage = distance <= radius - 8 ? 256 : (unsigned int)((radius + 8 - distance) * 16);
        point(i, j, color, coverage);
    }
}

static const unsigned char *glyph(const unsigned char *font, unsigned char c)
{
    return font + (c >= 32 ? c - 32 : 0) * GLYPH_BYTES;
}

static unsigned int sample(const unsigned char *bitmap, int x, int y)
{
    int col = clamp(x >> 8, 0, SOURCE_EM - 1), row = clamp(y >> 8, 0, SOURCE_H - 1);
    int fx = x & 255, fy = y & 255;
    int next_col = min(col + 1, SOURCE_EM - 1), next_row = min(row + 1, SOURCE_H - 1);
    unsigned int upper = bitmap[row * SOURCE_EM + col] * (256 - fx) + bitmap[row * SOURCE_EM + next_col] * fx;
    unsigned int lower = bitmap[next_row * SOURCE_EM + col] * (256 - fx) +
                         bitmap[next_row * SOURCE_EM + next_col] * fx;
    return (upper * (256 - fy) + lower * fy + 32768) >> 16;
}

/* Draws rows [first_row, last_row) of a glyph scaled to em pixels. */
static void draw_glyph_rows(const unsigned char *data, int left, int top, int em, uint32_t color,
                            int first_row, int last_row)
{
    int step = SOURCE_EM * 256 / em, origin = max(0, step / 2 - 128);
    for (int j = first_row; j < last_row; ++j)
        for (int i = 0; i < em; ++i) {
            unsigned int alpha = sample(data + 1, origin + i * step, origin + j * step);
            if (alpha) point(left + i, top + j, color, alpha + (alpha == 255));
        }
}

static void draw_glyph(const unsigned char *data, int left, int top, int em, uint32_t color)
{
    draw_glyph_rows(data, left, top, em, color, 0, SOURCE_H * em / SOURCE_EM);
}

static int p_text_width(const char *text, int size_px)
{
    int total = 0;
    for (; *text; ++text)
        total += max(1, (glyph(login_font, (unsigned char)*text)[0] * size_px + SOURCE_EM / 2) / SOURCE_EM);
    return total;
}

static int p_text(int x, int y, const char *text, int size_px, uint32_t color)
{
    int left = x;
    for (; *text; ++text) {
        const unsigned char *data = glyph(login_font, (unsigned char)*text);
        if (*text != ' ') draw_glyph(data, left, y, size_px, color);
        left += max(1, (data[0] * size_px + SOURCE_EM / 2) / SOURCE_EM);
    }
    return left - x;
}

static void p_mono_char(int x, int y, unsigned char c, int cell_w, int cell_h, uint32_t color)
{
    if (c <= ' ') return;
    int em = min(cell_w * SOURCE_EM / 14, cell_h + 1);
    int advance = 14 * em / SOURCE_EM, rows = SOURCE_H * em / SOURCE_EM;
    /* Stay inside the cell: ink above it (the accent of É, Õ...) would not be
       erased when the cell is redrawn and would linger on the screen. */
    int top = y + (cell_h - rows) / 2, old_x = clip_x, old_w = clip_w;
    int left = max(clip_x, x), right = min(clip_x + clip_w, x + cell_w);
    if (right <= left) return;
    clip_x = left; clip_w = right - left; /* the same for the bars of '#' */
    draw_glyph_rows(glyph(theme_mono_font, c), x + (cell_w - advance) / 2, top, em, color,
                    max(0, y - top), min(rows, y + cell_h - top));
    clip_x = old_x; clip_w = old_w;
}

static void ring(int cx, int cy, int radius, int thickness, uint32_t color, int gap_top)
{
    int r16 = radius * 16, half = thickness * 8;
    for (int j = -radius - thickness; j <= radius + thickness; ++j)
        for (int i = -radius - thickness; i <= radius + thickness; ++i) {
            int sx = i * 16 + 8, sy = j * 16 + 8;
            if (gap_top && sy < 0 && abs_diff(sx, 0) < r16 / 2) continue;
            int distance = (int)isqrt((unsigned int)(sx * sx + sy * sy));
            int off = abs_diff(distance, r16);
            if (off >= half + 8) continue;
            point(cx + i, cy + j, color, off <= half - 8 ? 256 : (unsigned int)((half + 8 - off) * 16));
        }
}

static void p_icon(int kind, int x, int y, int s)
{
    int u = max(1, s / 16); /* stroke unit */
    switch (kind) {
    case THEME_ICON_FOLDER:
        p_fill(x + s / 16, y + s * 3 / 16, s * 6 / 16, s * 3 / 16, s / 16 + 1, 0xd08f13, 256);
        p_fill(x + s / 16, y + s * 4 / 16, s * 14 / 16, s * 10 / 16, s / 10 + 1, 0xe2a223, 256);
        p_gradient(x + s / 16, y + s * 6 / 16, s * 14 / 16, s * 8 / 16, s / 10 + 1,
                       0xffcf57, 0xf2ae2e, 256);
        break;
    case THEME_ICON_FILE:
        p_fill(x + s * 3 / 16, y + s / 16, s * 10 / 16, s * 14 / 16, s / 12 + 1, 0x9a96a3, 256);
        p_fill(x + s * 3 / 16 + u, y + s / 16 + u, s * 10 / 16 - 2 * u, s * 14 / 16 - 2 * u,
                   s / 14 + 1, 0xffffff, 256);
        for (int line = 0; line < 4; ++line)
            p_fill(x + s * 5 / 16, y + s * (5 + 2 * line) / 16, s * 6 / 16, u, 0, 0xc4c0cb, 256);
        break;
    case THEME_ICON_TERMINAL:
        p_gradient(x + s / 16, y + s * 2 / 16, s * 14 / 16, s * 12 / 16, s / 6, 0x3c3a42, 0x2a2830, 256);
        p_line(x + s * 4 / 16, y + s * 6 / 16, x + s * 7 / 16, y + s * 8 / 16, u + 1, THEME_ACCENT);
        p_line(x + s * 7 / 16, y + s * 8 / 16, x + s * 4 / 16, y + s * 10 / 16, u + 1, THEME_ACCENT);
        p_fill(x + s * 8 / 16, y + s * 10 / 16, s * 4 / 16, u + 1, 0, 0xf2f0f4, 256);
        break;
    case THEME_ICON_EDITOR:
        p_icon(THEME_ICON_FILE, x, y, s);
        p_line(x + s * 7 / 16, y + s * 12 / 16, x + s * 14 / 16, y + s * 5 / 16, u + 1, THEME_ACCENT);
        p_line(x + s * 6 / 16, y + s * 13 / 16, x + s * 7 / 16, y + s * 12 / 16, u + 1, 0x4a4650);
        break;
    case THEME_ICON_INFO:
        p_disk(x + s / 2, y + s / 2, s * 7 / 16, 0x3584e4, 256);
        p_disk(x + s / 2, y + s * 5 / 16, max(1, s / 14), 0xffffff, 256);
        p_fill(x + s / 2 - u, y + s * 7 / 16, 2 * u, s * 5 / 16, u, 0xffffff, 256);
        break;
    case THEME_ICON_GLOBE:
        p_disk(x + s / 2, y + s / 2, s * 7 / 16, 0x2f7fd8, 256);
        ring(x + s / 2, y + s / 2, s * 3 / 16, u, 0xbfdaf7, 0);
        p_fill(x + s * 2 / 16, y + s / 2 - u / 2, s * 12 / 16, u, 0, 0xbfdaf7, 256);
        p_fill(x + s / 2 - u / 2, y + s * 2 / 16, u, s * 12 / 16, 0, 0xbfdaf7, 256);
        break;
    case THEME_ICON_FIREFOX:
        p_disk(x + s / 2, y + s / 2, s * 7 / 16, 0xff7139, 256);
        p_disk(x + s / 2 + s / 16, y + s / 2 + s / 16, s * 4 / 16, 0x7a2ab0, 256);
        p_disk(x + s / 2 - s / 16, y + s / 2 - s / 32, s * 3 / 16, 0xffb03a, 200);
        break;
    case THEME_ICON_NETSURF:
        p_disk(x + s / 2, y + s / 2, s * 7 / 16, 0x2e9e5b, 256);
        p_line(x + s * 4 / 16, y + s * 9 / 16, x + s * 8 / 16, y + s * 6 / 16, u + 1, 0xffffff);
        p_line(x + s * 8 / 16, y + s * 6 / 16, x + s * 12 / 16, y + s * 9 / 16, u + 1, 0xffffff);
        break;
    case THEME_ICON_CLOSE:
        p_line(x + s * 5 / 16, y + s * 5 / 16, x + s * 11 / 16, y + s * 11 / 16, u + 1, 0xffffff);
        p_line(x + s * 11 / 16, y + s * 5 / 16, x + s * 5 / 16, y + s * 11 / 16, u + 1, 0xffffff);
        break;
    case THEME_ICON_POWER:
        ring(x + s / 2, y + s / 2 + s / 32, s * 5 / 16, u + 1, 0xffffff, 1);
        p_line(x + s / 2, y + s * 2 / 16, x + s / 2, y + s * 7 / 16, u + 1, 0xffffff);
        break;
    case THEME_ICON_HOME:
        p_line(x + s * 2 / 16, y + s * 8 / 16, x + s / 2, y + s * 3 / 16, u + 1, THEME_TEXT_MUTED);
        p_line(x + s / 2, y + s * 3 / 16, x + s * 14 / 16, y + s * 8 / 16, u + 1, THEME_TEXT_MUTED);
        p_fill(x + s * 4 / 16, y + s * 8 / 16, s * 8 / 16, s * 6 / 16, u, THEME_TEXT_MUTED, 256);
        break;
    case THEME_ICON_BACK:
        p_line(x + s * 4 / 16, y + s / 2, x + s * 12 / 16, y + s / 2, u + 1, THEME_TEXT_MUTED);
        p_line(x + s * 4 / 16, y + s / 2, x + s * 8 / 16, y + s * 4 / 16, u + 1, THEME_TEXT_MUTED);
        p_line(x + s * 4 / 16, y + s / 2, x + s * 8 / 16, y + s * 12 / 16, u + 1, THEME_TEXT_MUTED);
        break;
    case THEME_ICON_GRID:
        for (int row = 0; row < 3; ++row) for (int col = 0; col < 3; ++col)
            p_disk(x + s * (4 + 4 * col) / 16, y + s * (4 + 4 * row) / 16, max(1, s / 12), 0xffffff, 256);
        break;
    default:
        break;
    }
}

/* Public API: logical coordinates, scaled to framebuffer pixels. */
void theme_set_scale(int percent) { ui_scale = percent < 100 ? 100 : percent; }
static int sc(int value) { return value * ui_scale / 100; }
static int span(int start, int length) { return sc(start + length) - sc(start); }
static int unscale(int value) { return (value * 100 + ui_scale / 2) / ui_scale; }

void theme_wallpaper(int x, int y, int w, int h) { p_wallpaper(sc(x), sc(y), span(x, w), span(y, h)); }
void theme_fill(int x, int y, int w, int h, int radius, uint32_t color, unsigned int opacity)
{ p_fill(sc(x), sc(y), span(x, w), span(y, h), sc(radius), color, opacity); }
void theme_gradient(int x, int y, int w, int h, int radius, uint32_t top, uint32_t bottom,
                    unsigned int opacity)
{ p_gradient(sc(x), sc(y), span(x, w), span(y, h), sc(radius), top, bottom, opacity); }
void theme_outline(int x, int y, int w, int h, int radius, uint32_t color, unsigned int opacity)
{ p_outline(sc(x), sc(y), span(x, w), span(y, h), sc(radius), color, opacity); }
void theme_shadow(int x, int y, int w, int h, int radius, int blur, unsigned int opacity)
{ p_shadow(sc(x), sc(y), span(x, w), span(y, h), sc(radius), sc(blur), opacity); }
void theme_disk(int cx, int cy, int radius, uint32_t color, unsigned int opacity)
{ p_disk(sc(cx), sc(cy), sc(radius), color, opacity); }
void theme_line(int x1, int y1, int x2, int y2, int thickness, uint32_t color)
{ p_line(sc(x1), sc(y1), sc(x2), sc(y2), max(1, sc(thickness)), color); }
int theme_text_width(const char *text, int size_px) { return unscale(p_text_width(text, sc(size_px))); }
int theme_text(int x, int y, const char *text, int size_px, uint32_t color)
{ return unscale(p_text(sc(x), sc(y), text, sc(size_px), color)); }
void theme_mono_char(int x, int y, unsigned char c, int cell_w, int cell_h, uint32_t color)
{ p_mono_char(sc(x), sc(y), c, span(x, cell_w), span(y, cell_h), color); }
void theme_mono_char_px(int x, int y, unsigned char c, int cell_w, int cell_h, uint32_t color)
{ p_mono_char(x, y, c, cell_w, cell_h, color); }
void theme_icon(int kind, int x, int y, int size) { p_icon(kind, sc(x), sc(y), sc(size)); }

void theme_clip_none(void) { clip_x = clip_y = 0; clip_w = width; clip_h = height; }

void theme_clip(int x, int y, int w, int h)
{
    int right = min(width, sc(x + w)), bottom = min(height, sc(y + h));
    clip_x = max(0, sc(x));
    clip_y = max(0, sc(y));
    clip_w = max(0, right - clip_x);
    clip_h = max(0, bottom - clip_y);
}
