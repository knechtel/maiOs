/* Teclado PS/2 ABNT2 e serial, Ctrl+C e entrada de console dos programas Linux. */
#include "console.h"
#include "gui.h"
#include "gui_clipboard.h"
#include "gui_config.h"
#include "io.h"
#include "klock.h"
#include "net.h"
#include "scheduler.h"
#include "system.h"

static volatile uint8_t keyboard_ctrl_down;
static volatile uint8_t keyboard_interrupt;

/* Network waits run in C, so they must poll the PS/2 controller too. */
int maios_poll_keyboard_interrupt(void)
{
    /* The job must not read the keyboard: the desktop owns it. Ctrl+C in
     * the job's terminal sets pacman_job_cancel. */
    if (pacman_job_current()) {
        kernel_lock_yield_if_contended(); /* let the desktop run */
        return pacman_job_cancel;
    }
    if (task_current_id() != 0) return 0; /* nor must the Linux programs */
    maios_busy_pump();
    if (background_python_state == 1) return 0;
    while ((inb(0x64) & 0x21) == 1) {
        uint8_t scan = inb(0x60);
        if (scan == 0xE0) continue;
        uint8_t released = (scan & 0x80) != 0;
        uint8_t code = scan & 0x7f;
        if (code == 0x1d) keyboard_ctrl_down = !released;
        else if (!released && keyboard_ctrl_down && code == 0x2e)
            keyboard_interrupt = 1;
    }
    return keyboard_interrupt != 0;
}

void maios_clear_keyboard_interrupt(void) { keyboard_interrupt = 0; }

/* Teclado PS/2 Set 1 no layout brasileiro ABNT2. Caracteres acentuados
 * saem em Latin-1 (0xA0-0xFF), que é o que a fonte do terminal desenha; a
 * entrada dos programas Linux os converte para UTF-8. */
static const unsigned char keymap[128] = {
    [0x01]=0x1b,
    [0x02]='1',[0x03]='2',[0x04]='3',[0x05]='4',[0x06]='5',
    [0x07]='6',[0x08]='7',[0x09]='8',[0x0A]='9',[0x0B]='0',
    [0x0C]='-',[0x0D]='=',[0x0E]='\b',[0x0F]='\t',
    [0x10]='q',[0x11]='w',[0x12]='e',[0x13]='r',[0x14]='t',
    [0x15]='y',[0x16]='u',[0x17]='i',[0x18]='o',[0x19]='p',
    [0x1B]='[',[0x1C]='\n',[0x1E]='a',[0x1F]='s',
    [0x20]='d',[0x21]='f',[0x22]='g',[0x23]='h',[0x24]='j',
    [0x25]='k',[0x26]='l',[0x27]=0xE7,[0x29]='\'',
    [0x2B]=']',[0x2C]='z',[0x2D]='x',[0x2E]='c',[0x2F]='v',
    [0x30]='b',[0x31]='n',[0x32]='m',[0x33]=',',[0x34]='.',
    [0x35]=';',[0x37]='*',[0x39]=' ',
    [0x47]='7',[0x48]='8',[0x49]='9',[0x4A]='-',[0x4B]='4',[0x4C]='5',
    [0x4D]='6',[0x4E]='+',[0x4F]='1',[0x50]='2',[0x51]='3',[0x52]='0',
    [0x53]=',',[0x56]='\\',[0x73]='/',[0x7E]='.'
};
static const unsigned char shift_keymap[128] = {
    [0x02]='!',[0x03]='@',[0x04]='#',[0x05]='$',[0x06]='%',
    [0x08]='&',[0x09]='*',[0x0A]='(',[0x0B]=')',
    [0x0C]='_',[0x0D]='+',[0x1B]='{',[0x27]=0xC7,[0x29]='"',
    [0x2B]='}',[0x33]='<',[0x34]='>',[0x35]=':',[0x56]='|',[0x73]='?'
};
static const unsigned char altgr_keymap[128] = {
    [0x02]=0xB9,[0x03]=0xB2,[0x04]=0xB3,[0x05]=0xA3,[0x06]=0xA2,[0x07]=0xAC,
    [0x0D]=0xA7,[0x10]='/',[0x11]='?',[0x12]=0xB0,[0x1B]=0xAA,[0x2B]=0xBA,[0x73]=0xB0
};

/* Teclas mortas: acento agudo/grave (0x1A), til/circunflexo (0x28) e trema
 * (Shift+6). O acento fica pendente e se combina com a próxima tecla. */
enum { DEAD_NONE, DEAD_ACUTE, DEAD_GRAVE, DEAD_TILDE, DEAD_CIRCUMFLEX, DEAD_DIAERESIS };

static int dead_key_for(uint8_t code, uint8_t shifted)
{
    if (code == 0x1A) return shifted ? DEAD_GRAVE : DEAD_ACUTE;
    if (code == 0x28) return shifted ? DEAD_CIRCUMFLEX : DEAD_TILDE;
    if (code == 0x07 && shifted) return DEAD_DIAERESIS;
    return DEAD_NONE;
}

static unsigned char dead_key_spacing(int dead)
{
    static const unsigned char spacing[] = { 0, 0xB4, '`', '~', '^', 0xA8 };
    return spacing[dead];
}

static unsigned char dead_key_compose(int dead, unsigned char base)
{
    static const char *const letters[] = {
        "", "aeiouyAEIOUY", "aeiouAEIOU", "aonAON", "aeiouAEIOU", "aeiouyAEIOU"
    };
    static const unsigned char *const results[] = {
        (const unsigned char *)"",
        (const unsigned char *)"\xE1\xE9\xED\xF3\xFA\xFD\xC1\xC9\xCD\xD3\xDA\xDD",
        (const unsigned char *)"\xE0\xE8\xEC\xF2\xF9\xC0\xC8\xCC\xD2\xD9",
        (const unsigned char *)"\xE3\xF5\xF1\xC3\xD5\xD1",
        (const unsigned char *)"\xE2\xEA\xEE\xF4\xFB\xC2\xCA\xCE\xD4\xDB",
        (const unsigned char *)"\xE4\xEB\xEF\xF6\xFC\xFF\xC4\xCB\xCF\xD6\xDC"
    };
    for (size_t i = 0; letters[dead][i]; ++i)
        if ((unsigned char)letters[dead][i] == base) return results[dead][i];
    return 0;
}

/* Character that read_key_mode still owes after an uncombined dead key. */
static int keyboard_pending_key = -1;

/* Typed while a Linux program ran and never read by it: the next reader (the
 * maiOS shell) gets these keys first. */
static uint8_t keyboard_unread[1024];
static size_t keyboard_unread_offset, keyboard_unread_length;

void maios_linux_console_unread(const uint8_t *text, size_t length)
{
    if (keyboard_unread_offset == keyboard_unread_length)
        keyboard_unread_offset = keyboard_unread_length = 0;
    for (size_t i = 0; i < length && keyboard_unread_length < sizeof(keyboard_unread); ++i)
        if (text[i] == '\n' || text[i] == '\b' || (text[i] >= 0x20 && text[i] < 0x7f))
            keyboard_unread[keyboard_unread_length++] = text[i];
}

int keyboard_unread_waiting(void) { return keyboard_unread_offset < keyboard_unread_length; }

static uint8_t left_shift, right_shift, left_control, right_control, left_alt, altgr;
static uint8_t left_super, right_super;

/* Atalho do desktop que read_key acabou de devolver como 0x90. */
unsigned int keyboard_shortcut_mods, keyboard_shortcut_key;

/* MOD está apertado? Ctrl+Alt é AltGr, não atalho. */
int keyboard_mod_down(void)
{
    if ((gui_config.mod_keys & GUI_KEY_SUPER) && (left_super || right_super)) return 1;
    return (gui_config.mod_keys & GUI_KEY_ALT) && left_alt && !left_control && !right_control;
}

int keyboard_shift_down(void) { return left_shift || right_shift; }

static uint8_t keyboard_desktop_reader;

char read_desktop_key(void)
{
    keyboard_desktop_reader = 1;
    char key = read_key();
    keyboard_desktop_reader = 0;
    return key;
}

/* Ctrl+Shift+C e Ctrl+Shift+V, ou Ctrl+Insert e Shift+Insert. */
static uint8_t copy_paste_key(uint8_t code, uint8_t is_extended)
{
    int shift = left_shift || right_shift, control = left_control || right_control;
    if (is_extended && code == 0x52 && shift != control) return control ? KEY_COPY : KEY_PASTE;
    if (is_extended || !shift || !control || left_alt || altgr) return 0;
    return code == 0x2E ? KEY_COPY : code == 0x2F ? KEY_PASTE : 0;
}

static unsigned int shortcut_key(uint8_t code, uint8_t is_extended)
{
    if (is_extended) {
        switch (code) {
        case 0x1C: return '\n';
        case 0x35: return '/';
        case 0x48: return GUI_KEY_UP;
        case 0x50: return GUI_KEY_DOWN;
        case 0x4B: return GUI_KEY_LEFT;
        case 0x4D: return GUI_KEY_RIGHT;
        case 0x47: return GUI_KEY_HOME;
        case 0x4F: return GUI_KEY_END;
        case 0x53: return GUI_KEY_DELETE;
        case 0x49: return GUI_KEY_PAGE_UP;
        case 0x51: return GUI_KEY_PAGE_DOWN;
        case 0x52: return GUI_KEY_INSERT;
        default: return 0;
        }
    }
    if (code >= 0x3B && code <= 0x44) return GUI_KEY_F1 + code - 0x3Bu;
    if (code == 0x57 || code == 0x58) return GUI_KEY_F1 + 10u + (code - 0x57u);
    return keymap[code];
}

/* Bytes da serial lidos depois de um ESC que não era uma seta. */
static uint8_t serial_pending[4], serial_pending_offset, serial_pending_length;

char read_key_mode(int wait)
{
    static uint8_t caps_lock, extended;
    static int dead_key;
    if (keyboard_pending_key >= 0) {
        char pending = (char)keyboard_pending_key;
        keyboard_pending_key = -1;
        return pending;
    }
    if (keyboard_unread_waiting()) return (char)keyboard_unread[keyboard_unread_offset++];
    /* Um programa Linux recebe a colagem em UTF-8 (gui_terminal.c). */
    if (!keyboard_desktop_reader && clipboard_paste_waiting()) return (char)clipboard_paste_key();
    for (;;) {
        if (wait && !gui_desktop_active && gui_mouse_available) (void)gui_mouse_poll();
        if (gui_desktop_active && (inb(0x64) & 0x21) == 0x21) return 0;
        if (wait && network_stack_ready && !maios_background_server_active()) net_poll_without_keyboard();
        /* run-grub connects COM1 to the host terminal; pass its typed bytes
           through directly so Linux programs can read from the visible console. */
        if (serial_console_ready &&
            (serial_pending_offset < serial_pending_length || (inb(0x3FD) & 1u))) {
            uint8_t value;
            if (serial_pending_offset < serial_pending_length)
                value = serial_pending[serial_pending_offset++];
            else {
                serial_pending_offset = serial_pending_length = 0;
                value = inb(0x3F8);
            }
            if (value == 0x1B) {
                uint8_t lookahead[2];
                size_t lookahead_length = 0;
                unsigned int spins = 100000;
                while (!(inb(0x3FD) & 1u) && --spins) { }
                if (spins) {
                    lookahead[lookahead_length++] = inb(0x3F8);
                    spins = 100000;
                    while (!(inb(0x3FD) & 1u) && --spins) { }
                    if (spins) lookahead[lookahead_length++] = inb(0x3F8);
                }
                if (lookahead_length == 2 &&
                    (lookahead[0] == '[' || lookahead[0] == 'O')) {
                    switch (lookahead[1]) {
                    case 'A': return (char)0x80;
                    case 'B': return (char)0x81;
                    case 'D': return (char)0x82;
                    case 'C': return (char)0x83;
                    default: break;
                    }
                }
                for (size_t i = 0; i < lookahead_length; ++i)
                    serial_pending[serial_pending_length++] = lookahead[i];
                return (char)0x1B;
            }
            if (value == '\r') return '\n';
            if (value == 0x7f) return '\b';
            /* The host terminal sends UTF-8; keep Latin-1 internally. */
            if (value == 0xC2 || value == 0xC3) {
                unsigned int spins = 100000;
                while (!(inb(0x3FD) & 1u) && --spins) { }
                if (!spins) return '?';
                return (char)(((value & 0x03u) << 6) | (inb(0x3F8) & 0x3Fu));
            }
            if (value >= 0x80) continue;
            return (char)value;
        }
        if ((inb(0x64) & 1) && !(inb(0x64) & 0x20)) {
            uint8_t scan = inb(0x60);
            if (scan == 0xE0) { extended = 1; continue; }
            uint8_t is_extended = extended;
            extended = 0;
            uint8_t released = (scan & 0x80) != 0;
            uint8_t code = scan & 0x7F;
            if (!is_extended && code == 0x2A) { left_shift = !released; if(gui_desktop_active)return 0; continue; }
            if (!is_extended && code == 0x36) { right_shift = !released; if(gui_desktop_active)return 0; continue; }
            if (!is_extended && code == 0x1D) { left_control = !released; if(gui_desktop_active)return 0; continue; }
            if (is_extended && code == 0x1D) { right_control = !released; if(gui_desktop_active)return 0; continue; }
            if (!is_extended && code == 0x38) { left_alt = !released; if(gui_desktop_active)return 0; continue; }
            if (is_extended && code == 0x38) { altgr = !released; if(gui_desktop_active)return 0; continue; }
            if (is_extended && (code == 0x5B || code == 0x5C)) {
                if (code == 0x5B) left_super = !released;
                else right_super = !released;
                if (gui_desktop_active) return 0;
                continue;
            }
            if (!is_extended && code == 0x3A && !released) { caps_lock = !caps_lock; if(gui_desktop_active)return 0; continue; }
            if (released) { if(gui_desktop_active)return 0; continue; }
            if (gui_desktop_active && keyboard_mod_down()) {
                /* Com MOD nada é digitado, haja ou não atalho para a tecla. */
                keyboard_shortcut_key = shortcut_key(code, is_extended);
                keyboard_shortcut_mods = (left_shift || right_shift ? GUI_BIND_SHIFT : 0u) |
                                         (left_control || right_control ? GUI_BIND_CTRL : 0u);
                return keyboard_shortcut_key ? (char)0x90 : 0;
            }
            uint8_t clipboard_key = gui_desktop_active && !gui_browser_focused ? copy_paste_key(code, is_extended) : 0;
            if (clipboard_key) {
                if (keyboard_desktop_reader) return (char)clipboard_key;
                if (clipboard_key == KEY_COPY) { gui_terminal_copy(); return 0; }
                clipboard_paste_start(0);
                return clipboard_paste_waiting() ? (char)clipboard_paste_key() : 0;
            }
            if (!is_extended && code == 0x44 && gui_browser_focused) return (char)0x8e; /* F10 */
            if (!is_extended && code == 0x57 && gui_browser_focused) return (char)0x8f; /* F11 */
            if (!is_extended && code == 0x3c && gui_desktop_active) return (char)0x8b; /* F2 */
            if (!is_extended && code == 0x3d && gui_desktop_active) return (char)0x8c; /* F3 */
            if (!is_extended && code == 0x3e && gui_desktop_active) return (char)0x8d; /* F4 */
            if (is_extended) {
                if (code == 0x1C) return '\n'; /* keypad Enter */
                if (code == 0x35) return '/';  /* keypad / */
                if (code == 0x48) return (char)0x80;
                if (code == 0x50) return (char)0x81;
                if (code == 0x4B) return (char)0x82;
                if (code == 0x4D) return (char)0x83;
                if (code == 0x47) return (char)0x84;
                if (code == 0x4F) return (char)0x85;
                if (code == 0x53) return (char)0x86;
                if (code == 0x49) return (char)0x88;
                if (code == 0x51) return (char)0x89;
                if (code == 0x52) return (char)0x8A;
                continue;
            }
            uint8_t shifted = left_shift || right_shift;
            uint8_t control = left_control || right_control;
            /* AltGr, or Ctrl+Alt as on Windows, selects the third level. */
            uint8_t third_level = altgr || (control && left_alt);
            int dead = third_level ? DEAD_NONE : dead_key_for(code, shifted);
            if (dead) {
                if (dead_key) {
                    /* Two accents in a row: type the first one as a character. */
                    unsigned char spacing = dead_key_spacing(dead_key);
                    dead_key = dead_key == dead ? DEAD_NONE : dead;
                    return (char)spacing;
                }
                dead_key = dead;
                if (gui_desktop_active) return 0;
                continue;
            }
            unsigned char value = keymap[code];
            if (third_level && altgr_keymap[code]) value = altgr_keymap[code];
            else if ((value >= 'a' && value <= 'z') || value == 0xE7) {
                if (shifted != caps_lock) value = value == 0xE7 ? 0xC7 : (unsigned char)(value - ('a' - 'A'));
            } else if (shifted && shift_keymap[code]) value = shift_keymap[code];
            if (control && !third_level && value >= 'a' && value <= 'z')
                value = (unsigned char)(value - 'a' + 1);
            else if (control && !third_level && value >= 'A' && value <= 'Z')
                value = (unsigned char)(value - 'A' + 1);
            if (dead_key && value) {
                int pending_dead = dead_key;
                dead_key = DEAD_NONE;
                if (value == '\b' || value == 0x1b) continue; /* cancel the accent */
                unsigned char composed = dead_key_compose(pending_dead, value);
                if (composed) return (char)composed;
                unsigned char spacing = dead_key_spacing(pending_dead);
                if (value == ' ') return (char)spacing;
                keyboard_pending_key = value;
                return (char)spacing;
            }
            if (value) return (char)value;
        }
        if (!wait) return 0;
        /* Dorme até o próximo tick. Girar lendo portas ocupava a CPU e, no
         * QEMU, disputava com a thread de E/S: um pedido ao disco feito por
         * outra tarefa ficava segundos sem ser atendido. */
        uint64_t critical = scheduler_critical_suspend();
        scheduler_critical_resume(critical);
        if (critical >> 32 || !scheduler_can_block()) __asm__ volatile ("pause");
        else task_sleep_one_tick();
    }
}

char read_key(void)
{
    return read_key_mode(1);
}

/* ---- Entrada dos programas Linux ------------------------------------------- */

void console_program_key(const console_t *target, uint8_t key)
{
    char text[4] = {(char)key};
    size_t length = 1;
    const char *tail = 0;
    switch (key) {
    case 0x80: tail = "A"; break;
    case 0x81: tail = "B"; break;
    case 0x82: tail = "D"; break;
    case 0x83: tail = "C"; break;
    case 0x84: tail = "H"; break;
    case 0x85: tail = "F"; break;
    case 0x86: tail = "3~"; break;
    case 0x88: tail = "5~"; break;
    case 0x89: tail = "6~"; break;
    case 0x8A: tail = "2~"; break;
    default: break;
    }
    if (tail) {
        text[0] = 0x1b;
        text[1] = target->application_cursor_keys && key <= 0x83 ? 'O' : '[';
        for (length = 2; tail[length - 2]; ++length) text[length] = tail[length - 2];
    } else if (key >= 0xA0) { /* Latin-1 from the keyboard: programs read UTF-8 */
        text[0] = (char)(0xC0 | (key >> 6));
        text[1] = (char)(0x80 | (key & 0x3F));
        length = 2;
    } else if (!key || key >= 0x80) return; /* desktop shortcuts are no input */
    scheduler_critical_enter();
    unsigned int number = (unsigned int)(target - consoles);
    if (linux_console_room(number) >= length || key < 0x20)
        linux_console_input(number, (const uint8_t *)text, length);
    scheduler_critical_leave();
}

/* Gives the program every key that is waiting. Mouse bytes are consumed. */
static void console_program_feed(const console_t *target)
{
    while (keyboard_pending_key >= 0 || keyboard_unread_waiting() ||
           serial_pending_offset < serial_pending_length ||
           (serial_console_ready && (inb(0x3FD) & 1u)) || (inb(0x64) & 1u)) {
        /* With its buffer full the program is not reading: only the serial port
         * can wait, and Ctrl+C has to go through. */
        if (linux_console_room((unsigned int)(target - consoles)) < 4u && !(inb(0x64) & 1u)) return;
        if ((inb(0x64) & 0x21u) == 0x21u) {
            if (gui_mouse_available) (void)gui_mouse_poll();
            else (void)inb(0x60);
            continue;
        }
        console_program_key(target, (uint8_t)read_key_mode(0));
    }
}

int console_program_wait(uint32_t pid)
{
    int status = 0;
    do {
        if (gui_desktop_active) maios_busy_pump();
        else console_program_feed(console);
    } while (!linux_launch_wait(pid, scheduler_ticks() + 1u, &status));
    return status;
}

void console_program_unread(const console_t *target)
{
    int byte;
    while ((byte = linux_console_take((unsigned int)(target - consoles))) >= 0) {
        uint8_t key = (uint8_t)byte;
        maios_linux_console_unread(&key, 1);
    }
}

/* ---- Colagem ---------------------------------------------------------------- */

static const console_t *paste_target;

void console_paste_start(const console_t *target)
{
    paste_target = target;
    clipboard_paste_start(target->bracketed_paste);
}

void console_paste_stop(const console_t *target)
{
    if (paste_target != target) return;
    paste_target = 0;
    clipboard_paste_stop();
}

void console_paste_pump(void)
{
    if (!paste_target) return;
    unsigned int number = (unsigned int)(paste_target - consoles);
    scheduler_critical_enter();
    while (clipboard_paste_waiting() && linux_console_room(number)) {
        uint8_t byte = (uint8_t)clipboard_paste_byte();
        linux_console_input(number, &byte, 1);
    }
    scheduler_critical_leave();
    if (!clipboard_paste_waiting()) paste_target = 0;
}
