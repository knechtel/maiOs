/* Área de transferência do desktop. Não depende da tela nem do teclado. */
#include "gui_clipboard.h"

char clipboard_text[CLIPBOARD_CAPACITY];
size_t clipboard_length;

static const char paste_begin[] = "\033[200~", paste_end[] = "\033[201~";
enum { PASTE_MARK = sizeof(paste_begin) - 1 };
enum { PASTE_IDLE, PASTE_BEGIN, PASTE_TEXT, PASTE_END };
static int paste_state, paste_bracketed;
static size_t paste_offset;

void clipboard_clear(void)
{
    clipboard_paste_stop();
    for (size_t i = 0; i < sizeof(clipboard_text); ++i) ((volatile char *)clipboard_text)[i] = 0;
    clipboard_length = 0;
}

/* Bytes do caractere UTF-8 em text, ou 0 se for inválido. */
static size_t utf8_size(const char *text, size_t left)
{
    uint8_t c = (uint8_t)text[0];
    size_t size = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 :
                  c >= 0xF0 && c < 0xF5 ? 4 : 0;
    if (!size || size > left) return 0;
    for (size_t i = 1; i < size; ++i) if (((uint8_t)text[i] & 0xC0) != 0x80) return 0;
    return size;
}

void clipboard_set(const char *text, size_t length)
{
    clipboard_paste_stop();
    clipboard_length = 0;
    for (size_t i = 0; i < length;) {
        size_t size = utf8_size(text + i, length - i);
        uint8_t c = (uint8_t)text[i];
        /* C2 80 a C2 9F são controles também. */
        int control = size == 1 ? (c < 0x20 && c != '\n' && c != '\t') || c == 0x7f :
                      size == 2 && c == 0xC2 && (uint8_t)text[i + 1] < 0xA0;
        if (control) { i += size; continue; }
        size_t bytes = size ? size : 1;
        if (clipboard_length + bytes > sizeof(clipboard_text)) return;
        for (size_t j = 0; j < bytes; ++j) clipboard_text[clipboard_length++] = size ? text[i + j] : '?';
        i += bytes;
    }
}

void clipboard_set_cells(const uint16_t *cells, size_t cols, size_t first, size_t last)
{
    clipboard_paste_stop();
    clipboard_length = 0;
    for (size_t row = first / cols; row <= last / cols; ++row) {
        size_t from = row == first / cols ? first % cols : 0;
        size_t to = row == last / cols ? last % cols + 1 : cols, end = to;
        while (end > from && (uint8_t)cells[row * cols + end - 1] <= ' ') --end;
        for (size_t x = from; x < end; ++x) {
            uint8_t c = (uint8_t)cells[row * cols + x];
            if (clipboard_length + 2 > sizeof(clipboard_text)) return;
            if (c < 0x20 || (c >= 0x7f && c < 0xA0)) c = ' ';
            if (c >= 0x80) {
                clipboard_text[clipboard_length++] = (char)(0xC0 | (c >> 6));
                c = (uint8_t)(0x80 | (c & 0x3F));
            }
            clipboard_text[clipboard_length++] = (char)c;
        }
        if (row != last / cols && end < cols && clipboard_length < sizeof(clipboard_text))
            clipboard_text[clipboard_length++] = '\n';
    }
}

int clipboard_next(size_t *offset)
{
    if (*offset >= clipboard_length) return -1;
    const char *text = clipboard_text + *offset;
    size_t size = utf8_size(text, clipboard_length - *offset);
    *offset += size ? size : 1;
    if (size == 1) return (uint8_t)text[0];
    if (size == 2 && (uint8_t)text[0] <= 0xC3) return ((text[0] & 3) << 6) | (text[1] & 0x3F);
    return '?';
}

void clipboard_paste_start(int bracketed)
{
    if (!clipboard_length) return;
    paste_bracketed = bracketed;
    paste_state = bracketed ? PASTE_BEGIN : PASTE_TEXT;
    paste_offset = 0;
}

void clipboard_paste_stop(void) { paste_state = PASTE_IDLE; }

int clipboard_paste_waiting(void) { return paste_state != PASTE_IDLE; }

int clipboard_paste_key(void)
{
    int key = paste_state == PASTE_IDLE ? -1 : clipboard_next(&paste_offset);
    if (paste_offset >= clipboard_length) paste_state = PASTE_IDLE;
    return key;
}

int clipboard_paste_byte(char *echo)
{
    *echo = 0;
    if (paste_state == PASTE_BEGIN || paste_state == PASTE_END) {
        uint8_t byte = (uint8_t)(paste_state == PASTE_BEGIN ? paste_begin : paste_end)[paste_offset];
        if (++paste_offset == PASTE_MARK) {
            paste_offset = 0;
            paste_state = paste_state == PASTE_BEGIN ? PASTE_TEXT : PASTE_IDLE;
        }
        return byte;
    }
    if (paste_state != PASTE_TEXT) return -1;
    uint8_t byte = (uint8_t)clipboard_text[paste_offset];
    if ((byte & 0xC0) != 0x80) {
        size_t offset = paste_offset;
        *echo = (char)clipboard_next(&offset);
    }
    if (++paste_offset == clipboard_length) {
        paste_offset = 0;
        paste_state = paste_bracketed ? PASTE_END : PASTE_IDLE;
    }
    return byte;
}
