/* SzpontOS - terminal settings
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static const struct control {
    const char *name;
    int index;
    cc_t initial;
} controls[] = {
    {"intr", VINTR, 3}, {"quit", VQUIT, 28}, {"erase", VERASE, 127},
    {"kill", VKILL, 21}, {"eof", VEOF, 4}, {"eol", VEOL, 0},
    {"eol2", VEOL2, 0}, {"swtch", VSWTC, 0}, {"start", VSTART, 17},
    {"stop", VSTOP, 19}, {"susp", VSUSP, 26}, {"rprnt", VREPRINT, 18},
    {"werase", VWERASE, 23}, {"lnext", VLNEXT, 22}, {"discard", VDISCARD, 0},
    {"min", VMIN, 1}, {"time", VTIME, 0},
};

enum field { INPUT, OUTPUT, CONTROL, LOCAL };
static const struct mode {
    const char *name;
    enum field field;
    tcflag_t bit;
    bool sane;
} modes[] = {
    {"ignbrk", INPUT, IGNBRK, false}, {"brkint", INPUT, BRKINT, false},
    {"ignpar", INPUT, IGNPAR, false}, {"parmrk", INPUT, PARMRK, false},
    {"inpck", INPUT, INPCK, false}, {"istrip", INPUT, ISTRIP, false},
    {"inlcr", INPUT, INLCR, false}, {"igncr", INPUT, IGNCR, false},
    {"icrnl", INPUT, ICRNL, true}, {"iuclc", INPUT, IUCLC, false},
    {"ixon", INPUT, IXON, true}, {"ixany", INPUT, IXANY, false},
    {"ixoff", INPUT, IXOFF, false}, {"iutf8", INPUT, IUTF8, true},
    {"opost", OUTPUT, OPOST, true}, {"olcuc", OUTPUT, OLCUC, false},
    {"onlcr", OUTPUT, ONLCR, true}, {"ocrnl", OUTPUT, OCRNL, false},
    {"onocr", OUTPUT, ONOCR, false}, {"onlret", OUTPUT, ONLRET, false},
    {"cread", CONTROL, CREAD, true}, {"parenb", CONTROL, PARENB, false},
    {"isig", LOCAL, ISIG, true}, {"icanon", LOCAL, ICANON, true},
    {"iexten", LOCAL, IEXTEN, true}, {"echo", LOCAL, ECHO, true},
    {"echoe", LOCAL, ECHOE, true}, {"echok", LOCAL, ECHOK, true},
    {"echonl", LOCAL, ECHONL, false}, {"echoctl", LOCAL, ECHOCTL, true},
    {"echoke", LOCAL, ECHOKE, true}, {"noflsh", LOCAL, NOFLSH, false},
    {"tostop", LOCAL, TOSTOP, false},
};

static tcflag_t *flags(struct termios *t, enum field field) {
    tcflag_t *words[] = {&t->c_iflag, &t->c_oflag, &t->c_cflag, &t->c_lflag};
    return words[field];
}

static void set_mode(struct termios *t, const struct mode *m, bool enable) {
    tcflag_t *word = flags(t, m->field);
    if (enable) *word |= m->bit;
    else *word &= ~m->bit;
}

static bool mode_arg(struct termios *t, const char *arg) {
    if (!strcmp(arg, "sane")) {
        for (size_t i = 0; i < COUNT(modes); i++) set_mode(t, &modes[i], modes[i].sane);
        for (size_t i = 0; i < COUNT(controls); i++)
            t->c_cc[controls[i].index] = controls[i].initial;
        t->c_cflag = (t->c_cflag & ~CSIZE) | CS8;
    } else if (!strcmp(arg, "raw") || !strcmp(arg, "-cooked")) {
        t->c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON | IXOFF | IUCLC);
        t->c_oflag &= ~OPOST;
        t->c_cflag = (t->c_cflag & ~(CSIZE | PARENB)) | CS8;
        t->c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
        t->c_cc[VMIN] = 1;
        t->c_cc[VTIME] = 0;
    } else if (!strcmp(arg, "cooked") || !strcmp(arg, "-raw")) {
        t->c_iflag &= ~(IGNCR | INLCR);
        t->c_iflag |= ICRNL | IXON | BRKINT;
        t->c_oflag |= OPOST | ONLCR;
        t->c_lflag |= ICANON | ISIG | IEXTEN | ECHO;
    } else {
        bool enable = *arg != '-';
        if (!enable) arg++;
        for (size_t i = 0; i < COUNT(modes); i++) {
            if (!strcmp(arg, modes[i].name)) {
                set_mode(t, &modes[i], enable);
                return true;
            }
        }
        return false;
    }
    return true;
}

static void show(struct termios *t, const struct winsize *ws, bool all) {
    printf("rows %u; columns %u; line = %u;\n", (unsigned)ws->ws_row,
           (unsigned)ws->ws_col, (unsigned)t->c_line);
    if (all) {
        printf("iflag = 0x%x; oflag = 0x%x; cflag = 0x%x; lflag = 0x%x; ispeed = %u; ospeed = %u;\n",
               t->c_iflag, t->c_oflag, t->c_cflag, t->c_lflag, t->c_ispeed, t->c_ospeed);
    }
    for (size_t i = 0; i < COUNT(controls); i++) {
        int index = controls[i].index;
        unsigned c = t->c_cc[index];
        bool numeric = index == VMIN || index == VTIME;
        if (!all && !numeric && c == controls[i].initial) continue;
        printf("%s = ", controls[i].name);
        if (numeric) printf("%u", c);
        else if (c == _POSIX_VDISABLE) printf("<undef>");
        else if (c < 32 || c == 127) printf("^%c", (int)(c ^ 64));
        else if (c > 126 || c == ' ') printf("0x%02x", c);
        else putchar((int)c);
        printf(";%c", (i + 1 == COUNT(controls) || (all && i % 5 == 4)) ? '\n' : ' ');
    }
    bool start = true;
    for (size_t i = 0; i < COUNT(modes); i++) {
        const struct mode *m = &modes[i];
        bool on = (*flags(t, m->field) & m->bit) != 0;
        if (!all && on == m->sane) continue;
        if (!start) putchar(' ');
        printf("%s%s", on ? "" : "-", m->name);
        start = all && (i + 1 == COUNT(modes) || modes[i + 1].field != m->field);
        if (start) putchar('\n');
    }
    if (!start) putchar('\n');
}

/* Encode fields explicitly: padding is not terminal state. */
static void save(const struct termios *t) {
    printf("%x:%x:%x:%x:%x:%x:%x", t->c_iflag, t->c_oflag, t->c_cflag,
           t->c_lflag, (unsigned)t->c_line, t->c_ispeed, t->c_ospeed);
    for (int i = 0; i < NCCS; i++) printf(":%x", (unsigned)t->c_cc[i]);
    putchar('\n');
}

static bool number(const char **p, unsigned base, unsigned max, unsigned *out) {
    const char *s = *p;
    unsigned n = 0;
    while (*s && *s != ':') {
        unsigned d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
        else return false;
        if (d >= base || n > (max - d) / base) return false;
        n = n * base + d;
        s++;
    }
    if (s == *p) return false;
    *p = s;
    *out = n;
    return true;
}

static bool restore(struct termios *t, const char *s) {
    unsigned v[7 + NCCS];
    for (size_t i = 0; i < COUNT(v); i++) {
        if (i && *s++ != ':') return false;
        if (!number(&s, 16, i == 4 || i >= 7 ? UCHAR_MAX : UINT_MAX, &v[i])) return false;
    }
    if (*s) return false;
    t->c_iflag = v[0];
    t->c_oflag = v[1];
    t->c_cflag = v[2];
    t->c_lflag = v[3];
    t->c_line = v[4];
    t->c_ispeed = v[5];
    t->c_ospeed = v[6];
    for (int i = 0; i < NCCS; i++) t->c_cc[i] = v[7 + i];
    return true;
}

static bool control_value(const char *s, int index, cc_t *out) {
    unsigned base = 10, n;
    if (index != VMIN && index != VTIME) {
        if (!strcmp(s, "undef") || !strcmp(s, "^-") || !strcmp(s, "<undef>")) {
            *out = _POSIX_VDISABLE;
            return true;
        }
        if (*s && !s[1]) {
            *out = (cc_t)*s;
            return true;
        }
        if (*s == '^' && s[1] && !s[2]) {
            char c = s[1];
            if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
            if (c != '?' && (c < '@' || c > '_')) return false;
            *out = c ^ 64;
            return true;
        }
        if (!strncmp(s, "0x", 2)) {
            s += 2;
            base = 16;
        } else if (*s == '0') base = 8;
    }
    if (!number(&s, base, UCHAR_MAX, &n) || *s) return false;
    *out = n;
    return true;
}

int main(int argc, char **argv) {
    struct termios original = {0};
    struct winsize ws = {0};
    if (tcgetattr(STDIN_FILENO, &original) < 0) {
        perror("stty: standard input");
        return 1;
    }
    if (argc == 2 && !strcmp(argv[1], "-g")) {
        save(&original);
        return 0;
    }
    if (argc == 1 || (argc == 2 && (!strcmp(argv[1], "-a") || !strcmp(argv[1], "size")))) {
        if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) < 0) {
            perror("stty: get window size");
            return 1;
        }
        if (argc == 2 && !strcmp(argv[1], "size"))
            printf("%u %u\n", (unsigned)ws.ws_row, (unsigned)ws.ws_col);
        else show(&original, &ws, argc == 2);
        return 0;
    }

    struct termios next;
    memcpy(&next, &original, sizeof(next));
    unsigned rows = 0, cols = 0;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (mode_arg(&next, arg)) continue;
        if (strchr(arg, ':')) {
            if (restore(&next, arg)) continue;
            fprintf(stderr, "stty: invalid saved settings\n");
            return 1;
        }
        bool row = !strcmp(arg, "rows");
        bool col = !strcmp(arg, "cols") || !strcmp(arg, "columns");
        int index = -1;
        if (!strcmp(arg, "reprint")) index = VREPRINT;
        for (size_t j = 0; j < COUNT(controls); j++)
            if (!strcmp(arg, controls[j].name)) index = controls[j].index;
        if (!row && !col && index < 0) {
            fprintf(stderr, "stty: invalid setting: %s\n", arg);
            return 1;
        }
        if (++i == argc) {
            fprintf(stderr, "stty: missing value for %s\n", arg);
            return 1;
        }
        const char *value = argv[i];
        if (row || col) {
            unsigned *dim = row ? &rows : &cols;
            if (number(&value, 10, USHRT_MAX, dim) && !*value && *dim) continue;
        } else if (control_value(value, index, &next.c_cc[index])) continue;
        fprintf(stderr, "stty: invalid value for %s: %s\n", arg, argv[i]);
        return 1;
    }

    /* Read dimensions only when needed, preserving pixel sizes and the other axis. */
    if (rows || cols) {
        if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) < 0) {
            perror("stty: get window size");
            return 1;
        }
        if (rows) ws.ws_row = rows;
        if (cols) ws.ws_col = cols;
    }
    bool changed = memcmp(&next, &original, sizeof(next)) != 0;
    if (changed && tcsetattr(STDIN_FILENO, TCSANOW, &next) < 0) {
        perror("stty: set terminal attributes");
        return 1;
    }
    if ((rows || cols) && ioctl(STDIN_FILENO, TIOCSWINSZ, &ws) < 0) {
        perror("stty: set window size");
        if (changed && tcsetattr(STDIN_FILENO, TCSANOW, &original) < 0)
            perror("stty: restore terminal attributes");
        return 1;
    }
    return 0;
}
