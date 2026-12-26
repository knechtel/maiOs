/* Login local: tela de texto e tela gráfica. */
#include "console.h"
#include "e1000.h"
#include "fslock.h"
#include "gui.h"
#include "klock.h"
#include "login_screen.h"
#include "net.h"
#include "platform_power.h"
#include "scheduler.h"
#include "system.h"
#include "terminal_auth.h"

static size_t read_login_field(char *buffer, size_t capacity, int mask)
{
    size_t length = 0, excess = 0;
    for (;;) {
        unsigned char key = (unsigned char)read_key();
        if (key == '\n') {
            put_char('\n');
            buffer[length] = 0;
            return excess ? capacity : length;
        }
        if (key == '\b') {
            if (excess) --excess;
            else if (length) {
                buffer[--length] = 0;
                put_char('\b');
            }
        } else if (key >= 0x20 && key < 0x7f) {
            if (length + 1 == capacity) ++excess;
            else {
                buffer[length++] = (char)key;
                put_char(mask ? '*' : (char)key);
            }
        }
    }
}

static int login_submit(int *setup, const char *user, const char *password,
                        size_t length, const char *confirmation)
{
    if (!*setup) return terminal_auth_verify(user, password, length);
    if (!terminal_auth_valid_user(user) || length < TERMINAL_PASSWORD_MIN ||
        length >= TERMINAL_PASSWORD_CAPACITY || !streq(password, confirmation)) return 0;
    if (!terminal_auth_create(user, password, length)) return -1;
    *setup = 0;
    return 1;
}

static void login_retry_delay(void)
{
    uint64_t retry_at = scheduler_ticks() + 100;
    while (scheduler_ticks() < retry_at) kernel_lock_wait_interrupt();
}

void text_login(int *setup)
{
    char user[TERMINAL_USER_CAPACITY], password[TERMINAL_PASSWORD_CAPACITY];
    char confirmation[TERMINAL_PASSWORD_CAPACITY] = {0};
    print(*setup ? "\nCrie a conta local do MaiOS. Use pelo menos 12 caracteres na senha.\n"
                 : "\nAutenticacao do MaiOS\n");
    while (!local_session_active) {
        print("Login: ");
        size_t user_length = read_login_field(user, sizeof(user), 0);
        print("Senha: ");
        size_t password_length = read_login_field(password, sizeof(password), 1);
        size_t confirmation_length = 0;
        if (*setup) {
            print("Confirme a senha: ");
            confirmation_length = read_login_field(confirmation, sizeof(confirmation), 1);
        }
        print("Verificando credenciais...\n");
        int result = 0;
        if (user_length < sizeof(user) && password_length < sizeof(password) &&
            confirmation_length < sizeof(confirmation))
            result = login_submit(setup, user, password, password_length, confirmation);
        terminal_auth_clear(password, sizeof(password));
        terminal_auth_clear(confirmation, sizeof(confirmation));
        local_session_active = result == 1;
        if (!local_session_active) {
            print(result < 0 ? "Nao foi possivel gravar a conta no disco.\n" :
                  *setup ? "Confira o usuario e a confirmacao da senha.\n" :
                           "Usuario ou senha invalidos.\n");
            login_retry_delay();
        }
    }
}

static login_control_t next_login_control(const login_view_t *view)
{
    if (view->settings) return view->focus == LOGIN_CLOCK_FORMAT ? LOGIN_SETTINGS : LOGIN_CLOCK_FORMAT;
    login_control_t control = view->focus + 1;
    if (control == LOGIN_SHUTDOWN && !view->can_shutdown) control = LOGIN_RESTART;
    return control >= LOGIN_CLOCK_FORMAT ? LOGIN_USER : control;
}

static int edit_login_value(char *value, size_t capacity, unsigned char key, int replace)
{
    size_t length = str_length(value);
    if (key == '\b') {
        if (replace) value[0] = 0;
        else if (length) value[length - 1] = 0;
        else return 0;
        return 1;
    }
    if (key < 0x20 || key >= 0x7f) return 0;
    if (replace) length = 0;
    if (length + 1 >= capacity) return 0;
    value[length] = (char)key;
    value[length + 1] = 0;
    return 1;
}

void graphical_login(int *setup)
{
    char user[TERMINAL_USER_CAPACITY] = {0};
    char password[TERMINAL_PASSWORD_CAPACITY] = {0};
    char confirmation[TERMINAL_PASSWORD_CAPACITY] = {0};
    char clock[40] = {0};
    const char *stored_user = *setup ? "" : terminal_auth_user();
    for (size_t i = 0; stored_user[i]; ++i) user[i] = stored_user[i];
    int replace_user = !*setup;
    login_view_t view = {
        .user = user, .password = password, .clock = clock,
        .status = *setup ? "Primeiro acesso: escolha um usu\341rio e uma senha." : "",
        .setup = *setup, .focus = LOGIN_USER, .clock_12h = gui_clock_12h,
        .can_shutdown = platform_can_shutdown(), .network_link = e1000_link_up()
    };
    login_clock(clock, gui_clock_12h);
    gui_cursor_restore();
    gui_mouse_x = (int)gui_width / 2;
    gui_mouse_y = (int)gui_height / 2;
    gui_mouse_init();
    login_screen_init(gui_fb, gui_pitch, (int)gui_width, (int)gui_height);
    login_screen_draw(&view, LOGIN_HEADER | LOGIN_FORM | LOGIN_FOOTER);
    if (gui_mouse_available) gui_cursor_draw();
    print(*setup ? "\nCrie a conta local do MaiOS.\nLogin: " : "\nAutenticacao do MaiOS\nLogin: ");

    int x = gui_mouse_x, y = gui_mouse_y;
    uint64_t next_clock = scheduler_ticks() + 100;
    uint64_t retry_at = 0;
    while (!local_session_active) {
        unsigned int dirty = 0;
        int click = gui_mouse_poll();
        unsigned char key = (unsigned char)read_key_mode(0);
        uint64_t now = scheduler_ticks();
        if (now >= next_clock) {
            char updated[40];
            login_clock(updated, gui_clock_12h);
            int link = e1000_link_up();
            if (link != view.network_link || !streq(clock, updated)) {
                view.network_link = link;
                for (size_t i = 0; (clock[i] = updated[i]); ++i) { }
                dirty |= LOGIN_HEADER;
            }
            if (network_stack_ready && !maios_background_server_active()) net_poll_without_keyboard();
            next_clock = now + 100;
        }
        login_control_t action = LOGIN_CONTROL_COUNT;
        if (click) action = login_screen_hit(&view, gui_mouse_x, gui_mouse_y);
        if (key == '\t') {
            view.focus = next_login_control(&view);
            if (view.focus == LOGIN_PASSWORD) print("Senha: ");
            dirty |= LOGIN_FIELDS | LOGIN_FOOTER;
        } else if (key == 27 && view.settings) {
            action = LOGIN_SETTINGS;
        } else if (key == '\n') {
            action = view.focus == LOGIN_PASSWORD ? LOGIN_SUBMIT : view.focus;
        } else if (!view.settings && (view.focus == LOGIN_USER || view.focus == LOGIN_PASSWORD)) {
            int in_user = view.focus == LOGIN_USER;
            char *field = in_user ? user : view.confirm ? confirmation : password;
            size_t capacity = in_user ? sizeof(user) : sizeof(password);
            if (edit_login_value(field, capacity, key, in_user && replace_user)) {
                if (in_user) replace_user = 0;
                put_char(key == '\b' ? '\b' : in_user ? (char)key : '*');
                dirty |= in_user ? LOGIN_USER_FIELD : LOGIN_PASSWORD_FIELD;
            }
        }

        switch (action) {
        case LOGIN_USER:
            view.focus = click ? LOGIN_USER : LOGIN_PASSWORD;
            if (!click) print("\nSenha: ");
            break;
        case LOGIN_PASSWORD:
            view.focus = LOGIN_PASSWORD;
            print("\nSenha: ");
            break;
        case LOGIN_VISIBILITY:
            view.focus = LOGIN_PASSWORD;
            view.visible = !view.visible;
            break;
        case LOGIN_SETTINGS:
            view.settings = !view.settings;
            view.focus = view.settings ? LOGIN_CLOCK_FORMAT : LOGIN_USER;
            view.visible = 0;
            dirty |= LOGIN_FORM;
            break;
        case LOGIN_CLOCK_FORMAT:
            view.focus = LOGIN_CLOCK_FORMAT;
            view.clock_12h = gui_clock_12h = !gui_clock_12h;
            login_clock(clock, gui_clock_12h);
            dirty |= LOGIN_FORM | LOGIN_HEADER;
            break;
        case LOGIN_RESTART:
            reboot();
            break;
        case LOGIN_SHUTDOWN:
            (void)sync_and_hold_disk();
            platform_shutdown();
            fs_lock_leave();
            view.status = "A plataforma n\343o concluiu o desligamento.";
            view.error = 1;
            break;
        case LOGIN_SUBMIT: {
            if (now < retry_at) break;
            if (*setup && !view.confirm) {
                if (!terminal_auth_valid_user(user) || str_length(password) < TERMINAL_PASSWORD_MIN) {
                    view.status = "Use um usu\341rio v\341lido e uma senha de pelo menos 12 caracteres.";
                    view.error = 1;
                    view.focus = !terminal_auth_valid_user(user) ? LOGIN_USER : LOGIN_PASSWORD;
                    break;
                }
                view.confirm = 1;
                view.password = confirmation;
                view.focus = LOGIN_PASSWORD;
                view.visible = view.error = 0;
                view.status = "Digite a senha novamente para confirmar.";
                print("\nConfirme a senha: ");
                break;
            }
            view.visible = view.error = 0;
            view.status = "Verificando credenciais...";
            gui_cursor_restore();
            login_screen_draw(&view, LOGIN_FIELDS);
            print("\nVerificando credenciais...\n");
            int result = login_submit(setup, user, password, str_length(password), confirmation);
            terminal_auth_clear(password, sizeof(password));
            terminal_auth_clear(confirmation, sizeof(confirmation));
            if (result == 1) {
                local_session_active = 1;
                break;
            }
            view.confirm = 0;
            view.password = password;
            view.focus = LOGIN_PASSWORD;
            view.error = 1;
            view.status = result < 0 ? "N\343o foi poss\355vel gravar a conta no disco." :
                *setup ? "As senhas n\343o conferem." : "Usu\341rio ou senha inv\341lidos.";
            print(result < 0 ? "Nao foi possivel gravar a conta no disco.\n" :
                  *setup ? "As senhas nao conferem.\n" : "Usuario ou senha invalidos.\n");
            print("Senha: ");
            retry_at = scheduler_ticks() + 100;
            break;
        }
        default:
            break;
        }
        if (local_session_active) break;
        if (action != LOGIN_CONTROL_COUNT) dirty |= LOGIN_FIELDS | LOGIN_FOOTER;
        if (view.settings && (dirty & LOGIN_FIELDS)) dirty |= LOGIN_FORM;
        if (dirty || x != gui_mouse_x || y != gui_mouse_y) {
            gui_cursor_restore();
            login_screen_draw(&view, dirty);
            if (gui_mouse_available) gui_cursor_draw();
            x = gui_mouse_x;
            y = gui_mouse_y;
        }
        if (!key && !click) kernel_lock_wait_interrupt();
    }
    gui_cursor_restore();
    terminal_auth_clear(password, sizeof(password));
    terminal_auth_clear(confirmation, sizeof(confirmation));
}
