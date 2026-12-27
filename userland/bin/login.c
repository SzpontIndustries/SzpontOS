/* SzpontOS console login. PID 1 supervises this session through shell exit. */
#include <SzpontSession/login_session.h>
#include <SzpontAccounts/terminal_auth.h>

int main(void) {
    struct termios sane;
    session_parent_t parent;
    if (geteuid() || session_parent(&parent) || getsid(0) != getpid() || tcsetpgrp(STDIN_FILENO, getpgrp()) ||
        tcgetattr(STDIN_FILENO, &sane)) return 1;
    if (load_system_session_settings()) return 1;
    sane.c_iflag = ICRNL;
    sane.c_oflag = OPOST | ONLCR;
    sane.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK;
    sane.c_cc[VINTR] = 3;
    sane.c_cc[VEOF] = 4;
    sane.c_cc[VERASE] = 127;
    sane.c_cc[VKILL] = 21;
    sane.c_cc[VQUIT] = 28;
    sane.c_cc[VSUSP] = 26;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &sane)) return 1;
    char name[64];
    for (;;) {
        int lock = terminal_line("login: ", name, sizeof(name), false) ?
                   terminal_authenticate(name, "Password: ") : -1;
        if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &sane)) return 1;
        struct passwd *pw = lock >= 0 ? getpwnam(name) : NULL;
        if (pw && pw->pw_uid >= 1000) {
            if (prepare_login_environment(pw, &parent, false, false)) {
                perror("login: cannot start session");
                return 1;
            }
            close(lock);
            bool system_profile = false;
            session_update_t activated;
            if (choose_console_profile_capture(pw->pw_dir, &system_profile, true, &activated)) return 1;
            if (system_profile && settings_system_session()) {
                perror("login: cannot isolate system settings");
                return 1;
            }
            char arg0[128];
            if (snprintf(arg0, sizeof(arg0), "-%s", strrchr(pw->pw_shell, '/') + 1) >= (int)sizeof(arg0)) return 1;
            profile_exec_t watch = profile_watch_exec(&activated, -1);
            execl(pw->pw_shell, arg0, (char *)NULL);
            profile_exec_failed(watch);
            perror("login: cannot execute shell");
            return 127;
        }
        if (lock >= 0) close(lock);
        fputs("Login incorrect\n", stderr);
        sleep(2);
    }
}
