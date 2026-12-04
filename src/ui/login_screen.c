#include "login_screen.h"

#define WHITE 0xfff7fa
#define MUTED 0xe2bed6
#define ORANGE 0xff620c

__asm__(".pushsection .rodata\n"
        ".globl login_font\n" /* shared with the desktop theme */
        "login_font:\n"
        ".incbin \"assets/login-font.bin\"\n"
        "login_logo_font:\n"
        ".incbin \"assets/login-logo-font.bin\"\n"
        ".popsection");
extern const unsigned char login_font[], login_logo_font[];

typedef struct { int x, y, w, h; } rect_t;
static const rect_t user_box = {614, 483, 444, 61};
static const rect_t password_box = {614, 565, 444, 61};
static const rect_t submit_box = {614, 650, 444, 58};
static const rect_t settings_box = {614, 454, 444, 253};

static uint32_t *pixels;
static unsigned int stride;
static int width, height, scale, offset_x, offset_y;
static uint16_t column_u[4096];

static int min(int a, int b) { return a < b ? a : b; }
static int max(int a, int b) { return a > b ? a : b; }
static int clamp(int n, int low, int high) { return min(high, max(low, n)); }

static int size(int value) { return value * scale / 1024; }
static int header_y(void) { return -offset_y * 1024 / scale; }
static int footer_y(void) { return offset_y * 1024 / scale; }
static int header_x(void) { return offset_x * 1024 / scale; }
static int px(int x) { return offset_x + size(x); }
static int py(int y) { return offset_y + size(y); }

static uint32_t blend(uint32_t a, uint32_t b, unsigned int opacity)
{
    unsigned int inverse = 256 - opacity;
    uint32_t rb = ((a & 0xff00ff) * inverse + (b & 0xff00ff) * opacity) >> 8;
    uint32_t g = ((a & 0x00ff00) * inverse + (b & 0x00ff00) * opacity) >> 8;
    return (rb & 0xff00ff) | (g & 0x00ff00);
}

/* Coordinates are normalized independently so the artwork fills every aspect ratio. */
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

static void restore(int x, int y, int w, int h)
{
    int right = min(width, x + w), bottom = min(height, y + h);
    for (int row = max(0, y); row < bottom; ++row) {
        uint32_t *line = pixels + row * stride;
        int v = row * 1024 / height;
        for (int col = max(0, x); col < right; ++col) line[col] = wallpaper(column_u[col], v);
    }
}

static void restore_box(rect_t area)
{
    restore(px(area.x), py(area.y), size(area.w) + 1, size(area.h) + 1);
}

static void point(int x, int y, uint32_t color, unsigned int opacity)
{
    if ((unsigned int)x >= (unsigned int)width || (unsigned int)y >= (unsigned int)height) return;
    uint32_t *pixel = pixels + y * stride + x;
    *pixel = opacity == 256 ? color : blend(*pixel, color, opacity);
}

/* Distances use sixteenths of a pixel. Blend across one pixel at the rim. */
static unsigned int edge_coverage(int distance_squared, int radius)
{
    int inner = max(0, radius - 8), outer = radius + 8;
    if (distance_squared <= inner * inner) return 256;
    if (distance_squared >= outer * outer) return 0;
    return (unsigned int)((outer * outer - distance_squared) * 256 /
                          (outer * outer - inner * inner));
}

static void rounded(rect_t box, int radius, uint32_t top, uint32_t bottom, unsigned int opacity)
{
    int w = size(box.w), h = size(box.h), r = min(radius * scale / 64, min(w, h) * 8);
    int left = px(box.x), y = py(box.y);
    for (int j = 0; j < h; ++j) {
        int sample_y = j * 16 + 8;
        int dy = max(0, max(r - sample_y, sample_y - (h * 16 - r)));
        uint32_t color = blend(top, bottom, (unsigned int)(j * 256 / h));
        for (int i = 0; i < w; ++i) {
            int sample_x = i * 16 + 8;
            int dx = max(0, max(r - sample_x, sample_x - (w * 16 - r)));
            unsigned int coverage = dx && dy ? edge_coverage(dx * dx + dy * dy, r) : 256;
            if (coverage) point(left + i, y + j, color, opacity * coverage / 256);
        }
    }
}

static void fill(rect_t box, int radius, uint32_t color, unsigned int opacity)
{
    rounded(box, radius, color, color, opacity);
}

static void disk(int x, int y, int radius, uint32_t color, unsigned int opacity)
{
    int cx = px(x), cy = py(y), r = radius * scale / 64, box = (r + 15) / 16;
    for (int j = -box; j <= box; ++j) for (int i = -box; i <= box; ++i) {
        unsigned int coverage = edge_coverage((i * i + j * j) * 256, r);
        if (coverage) point(cx + i, cy + j, color, opacity * coverage / 256);
    }
}

static void stroke(int x1, int y1, int x2, int y2, int thickness, uint32_t color)
{
    int left = px(min(x1, x2) - thickness), right = px(max(x1, x2) + thickness);
    int top = py(min(y1, y2) - thickness), bottom = py(max(y1, y2) + thickness);
    int x = px(x1), y = py(y1), dx = px(x2) - x, dy = py(y2) - y;
    int length = dx * dx + dy * dy, r = max(8, thickness * scale / 128);
    for (int j = top; j <= bottom; ++j) for (int i = left; i <= right; ++i) {
        int projection = (i - x) * dx + (j - y) * dy;
        int t = length ? clamp(projection, 0, length) * 256 / length : 0;
        int u = (i - x) * 16 - dx * t / 16, v = (j - y) * 16 - dy * t / 16;
        unsigned int coverage = edge_coverage(u * u + v * v, r);
        if (coverage) point(i, j, color, coverage);
    }
}

static const unsigned char *glyph(unsigned char c)
{
    return login_font + (c >= 32 ? c - 32 : 0) * 721;
}

static int text_width(const char *text, int em)
{
    int width_pixels = 0;
    for (; *text; ++text) width_pixels += max(1, glyph((unsigned char)*text)[0] * em / 24);
    return width_pixels;
}

static unsigned int sample_glyph(const unsigned char *bitmap, int w, int h, int x, int y)
{
    int col = x >> 8, row = y >> 8, fx = x & 255, fy = y & 255;
    col = clamp(col, 0, w - 1);
    row = clamp(row, 0, h - 1);
    int next_col = min(col + 1, w - 1), next_row = min(row + 1, h - 1);
    unsigned int top = bitmap[row * w + col] * (256 - fx) + bitmap[row * w + next_col] * fx;
    unsigned int bottom = bitmap[next_row * w + col] * (256 - fx) + bitmap[next_row * w + next_col] * fx;
    return (top * (256 - fy) + bottom * fy + 32768) >> 16;
}

static int draw_glyph(const unsigned char *data, int left, int top, int em,
                      int source_em, int source_h, uint32_t color)
{
    int advance = max(1, (data[0] * em + source_em / 2) / source_em);
    int step = source_em * 256 / em, origin = max(0, step / 2 - 128);
    for (int j = 0; j < em * source_h / source_em; ++j) {
        for (int i = 0; i < advance; ++i) {
            unsigned int alpha = sample_glyph(data + 1, source_em, source_h,
                                              origin + i * step, origin + j * step);
            if (alpha) point(left + i, top + j, color, alpha + (alpha == 255));
        }
    }
    return advance;
}

static void text(int x, int y, const char *value, int em, uint32_t color)
{
    int drawn_em = max(5, size(em));
    int left = px(x), top = py(y);
    for (; *value; ++value)
        left += draw_glyph(glyph((unsigned char)*value), left, top, drawn_em, 24, 30, color);
}

static void centered(int x, int y, const char *value, int em, uint32_t color)
{
    text(x - text_width(value, em) / 2, y, value, em, color);
}

static void logo(void)
{
    stroke(638, 205, 674, 163, 27, WHITE);
    stroke(674, 163, 699, 187, 27, 0xe9dce9);
    stroke(699, 187, 725, 162, 27, WHITE);
    stroke(725, 162, 763, 207, 27, ORANGE);
    stroke(722, 165, 730, 157, 13, 0xffc196);
    /* The wordmark has dedicated 96 px glyphs so it never enlarges the UI font. */
    int left = px(794);
    for (int i = 0; i < 5; ++i)
        left += draw_glyph(login_logo_font + i * (1 + 96 * 120), left, py(132),
                           size(78), 96, 120, WHITE);
    centered(836, 228, "I N D E P E N D E N T   O P E R A T I N G   S Y S T E M", 16, WHITE);
}

static void person(int x, int y, int r, uint32_t color)
{
    disk(x, y - r, r * 2 / 3, color, 256);
    fill((rect_t){x - r - r / 4, y, r * 5 / 2, r + r / 5}, r / 2, color, 256);
}

static void eye(int x, int y, int visible)
{
    stroke(x - 12, y, x - 5, y - 6, 3, MUTED);
    stroke(x - 5, y - 6, x + 5, y - 6, 3, MUTED);
    stroke(x + 5, y - 6, x + 12, y, 3, MUTED);
    stroke(x + 12, y, x + 5, y + 6, 3, MUTED);
    stroke(x + 5, y + 6, x - 5, y + 6, 3, MUTED);
    stroke(x - 5, y + 6, x - 12, y, 3, MUTED);
    disk(x, y, 3, WHITE, 256);
    if (visible) stroke(x - 11, y + 9, x + 11, y - 9, 3, WHITE);
}

static void power(int x, int y, uint32_t color)
{
    const int points[][2] = {{-6,-9},{-11,-4},{-11,4},{-6,10},{0,12},
                              {6,10},{11,4},{11,-4},{6,-9}};
    for (unsigned int i = 1; i < sizeof(points) / sizeof(points[0]); ++i)
        stroke(x + points[i-1][0], y + points[i-1][1], x + points[i][0], y + points[i][1], 3, color);
    stroke(x, y - 13, x, y - 2, 3, color);
}

static void network(int x, int y, int up)
{
    uint32_t color = up ? WHITE : 0xb694b0;
    fill((rect_t){x-4,y-10,8,7}, 1, color, 256);
    stroke(x,y-3,x,y+3,2,color);
    stroke(x-8,y+2,x+8,y+2,2,color);
    fill((rect_t){x-12,y+4,8,7}, 1, color, 256);
    fill((rect_t){x+4,y+4,8,7}, 1, color, 256);
    if (!up) stroke(x-13,y+12,x+13,y-12,2,color);
}

static void audio_unavailable(int x, int y)
{
    uint32_t color = 0xb694b0;
    fill((rect_t){x-12,y-4,6,8}, 1, color, 256);
    stroke(x-6,y-3,x,y-8,2,color);
    stroke(x,y-8,x,y+8,2,color);
    stroke(x,y+8,x-6,y+3,2,color);
    stroke(x+4,y-4,x+11,y+4,2,color);
    stroke(x+4,y+4,x+11,y-4,2,color);
}

static void field(rect_t box, int focused)
{
    fill(box, 14, focused ? 0xffd2eb : MUTED, focused ? 147 : 91);
    fill((rect_t){box.x+2,box.y+2,box.w-4,box.h-4}, 12, 0x4c1b48, 220);
}

static void value_text(const char *value, int y, int masked, int focused)
{
    int length = 0;
    while (value[length]) ++length;
    int first = max(0, length - (masked ? 19 : 22));
    if (!masked) while (text_width(value + first, 24) > 310) ++first;
    if (masked) {
        for (int i = first; i < length; ++i) disk(695 + (i-first)*16, y+15, 4, WHITE, 256);
        if (focused) stroke(690+(length-first)*16,y+4,690+(length-first)*16,y+24,2,WHITE);
    } else {
        text(690, y, value + first, 24, WHITE);
        int end = 690 + text_width(value + first, 24);
        if (focused) stroke(end+2,y+4,end+2,y+24,2,WHITE);
    }
}

static void form(const login_view_t *view, unsigned int regions)
{
    int full = (regions & LOGIN_FORM) != 0;
    if (full) restore_box((rect_t){505, 298, 662, 481});
    if (view->settings) {
        field(settings_box, 0);
        centered(836, 477, "Configura\347\365es", 27, WHITE);
        centered(836, 531, "Formato do rel\363gio", 20, MUTED);
        field((rect_t){698, 566, 276, 56}, view->focus == LOGIN_CLOCK_FORMAT);
        centered(836, 579, view->clock_12h ? "12 horas" : "24 horas", 22, WHITE);
        centered(836, 632, "Audio indispon\355vel", 17, MUTED);
        centered(836, 666, "Esc para fechar", 16, MUTED);
        return;
    }
    if (full) {
        disk(836, 384, 77, MUTED, 99);
        disk(836, 384, 75, 0x29072c, 220);
        person(836, 389, 28, WHITE);
    }

    if (full || (regions & LOGIN_USER_FIELD)) {
        if (!full) restore_box(user_box);
        field(user_box, view->focus == LOGIN_USER);
        person(652, 516, 10, MUTED);
        if (*view->user)
            value_text(view->user, 497, 0, view->focus == LOGIN_USER);
        else text(690, 497, "Usu\341rio", 24, MUTED);
    }
    if (full || (regions & LOGIN_PASSWORD_FIELD)) {
        if (!full) restore_box(password_box);
        field(password_box, view->focus == LOGIN_PASSWORD || view->focus == LOGIN_VISIBILITY);
        fill((rect_t){646, 582, 13, 16}, 6, MUTED, 256);
        fill((rect_t){648, 585, 9, 13}, 5, 0x682355, 256);
        fill((rect_t){642, 593, 21, 17}, 2, MUTED, 256);
        disk(652, 600, 2, 0x682355, 256);
        if (*view->password) value_text(view->password, 580, !view->visible, view->focus == LOGIN_PASSWORD);
        else text(690, 580, view->confirm ? "Confirme a senha" : "Senha", 24, MUTED);
        if (view->focus == LOGIN_VISIBILITY) disk(1028, 595, 20, MUTED, 75);
        eye(1028, 595, view->visible);
    }
    if (full || (regions & LOGIN_SIGN_IN)) {
        if (!full) restore_box((rect_t){505, 645, 662, 114});
        if (view->focus == LOGIN_SUBMIT) fill((rect_t){611,647,450,64}, 16, WHITE, 220);
        rounded(submit_box, 14, 0xff7217, 0xe94b00, 256);
        centered(836, 663, view->setup ? "Criar conta" : "Entrar", 25, WHITE);
        centered(836, 721, view->status, 18, view->error ? 0xffbbac : WHITE);
    }
}

static void footer_button(int x, const char *label, login_control_t control, const login_view_t *view)
{
    int y0 = footer_y();
    disk(x, 826 + y0, 26, MUTED, view->focus == control ? 220 : 88);
    disk(x, 826 + y0, 24, 0x5e2453, 226);
    if (control == LOGIN_SHUTDOWN) power(x, 826 + y0, WHITE);
    if (control == LOGIN_RESTART) {
        stroke(x-11,824 + y0,x-6,815 + y0,3,WHITE);
        stroke(x-6,815 + y0,x+5,815 + y0,3,WHITE);
        stroke(x+5,815 + y0,x+11,821 + y0,3,WHITE);
        stroke(x+11,814 + y0,x+11,823 + y0,3,WHITE);
        stroke(x+11,823 + y0,x+3,822 + y0,3,WHITE);
        stroke(x-11,830 + y0,x-5,837 + y0,3,WHITE);
        stroke(x-5,837 + y0,x+6,837 + y0,3,WHITE);
    }
    if (control == LOGIN_SETTINGS) {
        for (int i = -1; i <= 1; ++i) {
            int y = 826 + y0 + i * 7, knob = x + i * 4;
            stroke(x-11,y,x+11,y,2,WHITE);
            disk(knob,y,3,WHITE,256);
        }
    }
    centered(x, 853 + y0, label, 18, WHITE);
}

void login_screen_init(uint32_t *framebuffer, unsigned int pitch, int w, int h)
{
    pixels = framebuffer;
    stride = pitch / sizeof(*pixels);
    width = w;
    height = h;
    scale = min(width * 1024 / 1672, height * 1024 / 941);
    offset_x = (width - size(1672)) / 2;
    offset_y = (height - size(941)) / 2;
    for (int x = 0; x < width; ++x) column_u[x] = (uint16_t)(x * 1024 / width);
    restore(0, 0, width, height);
    logo();
}

void login_screen_draw(const login_view_t *view, unsigned int regions)
{
    if (regions & LOGIN_HEADER) {
        int x = header_x(), y = header_y();
        restore_box((rect_t){584, 5+y, 504, 39});
        centered(836, 5+y, view->clock, 22, WHITE);
        restore_box((rect_t){1499+x, 5+y, 167, 35});
        network(1535+x, 22+y, view->network_link);
        audio_unavailable(1585+x, 22+y);
        if (view->can_shutdown) power(1635+x, 22+y, WHITE);
    }
    if (regions & (LOGIN_FORM | LOGIN_FIELDS)) form(view, regions);
    if (regions & LOGIN_FOOTER) {
        restore_box((rect_t){600, 792+footer_y(), 473, 98});
        if (view->can_shutdown) footer_button(673, "Desligar", LOGIN_SHUTDOWN, view);
        footer_button(view->can_shutdown ? 827 : 750, "Reiniciar", LOGIN_RESTART, view);
        footer_button(view->can_shutdown ? 995 : 922, "Configura\347\365es", LOGIN_SETTINGS, view);
    }
}

static int contains(rect_t area, int x, int y)
{
    return x >= area.x && y >= area.y && x < area.x + area.w && y < area.y + area.h;
}

login_control_t login_screen_hit(const login_view_t *view, int x, int y)
{
    x = (x - offset_x) * 1024 / scale;
    y = (y - offset_y) * 1024 / scale;
    if (view->can_shutdown && (contains((rect_t){1614+header_x(), 1+header_y(), 43, 40}, x, y) ||
        contains((rect_t){616, 796+footer_y(), 114, 86}, x, y))) return LOGIN_SHUTDOWN;
    int restart = view->can_shutdown ? 827 : 750, settings = view->can_shutdown ? 995 : 922;
    if (contains((rect_t){restart-55, 796+footer_y(), 110, 86}, x, y)) return LOGIN_RESTART;
    if (contains((rect_t){settings-66, 796+footer_y(), 132, 86}, x, y)) return LOGIN_SETTINGS;
    if (view->settings)
        return contains((rect_t){698,566,276,56}, x, y) ? LOGIN_CLOCK_FORMAT : LOGIN_CONTROL_COUNT;
    if (contains(user_box, x, y)) return LOGIN_USER;
    if (contains(password_box, x, y)) return x >= 1000 ? LOGIN_VISIBILITY : LOGIN_PASSWORD;
    if (contains(submit_box, x, y)) return LOGIN_SUBMIT;
    return LOGIN_CONTROL_COUNT;
}
