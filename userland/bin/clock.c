/*
 * SzpontOS - /usr/bin/clock (Real-Time Precision Digital Clock & Uptime Monitor)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <errno.h>
#include <locale.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stopped;

static void stop_clock(int sig) {
    stopped = sig;
}

static int output(const char *text) {
    size_t left = strlen(text);
    while (left) {
        ssize_t written = write(STDOUT_FILENO, text, left);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            if (!written) errno = EIO;
            perror("clock: stdout");
            return -1;
        }
        left -= written;
        text += written;
    }
    return 0;
}

static const char *const digits[3][10] = {
    {" _ ", "   ", " _ ", " _ ", "   ", " _ ", " _ ", " _ ", " _ ", " _ "},
    {"| |", "  |", " _|", " _|", "|_|", "|_ ", "|_ ", "  |", "|_|", "|_|"},
    {"|_|", "  |", "|_ ", " _|", "  |", " _|", "|_|", "  |", "|_|", " _|"}
};

static int draw_clock(bool utc, bool line, bool tty, bool polish) {
    struct timespec real, mono;
    if (clock_gettime(CLOCK_REALTIME, &real) != 0 || clock_gettime(CLOCK_MONOTONIC, &mono) != 0) {
        perror("clock: clock_gettime");
        return -1;
    }

    struct tm tm;
    char stamp[256];
    if (!(utc ? gmtime_r(&real.tv_sec, &tm) : localtime_r(&real.tv_sec, &tm)) ||
        !strftime(stamp, sizeof(stamp), "%c %z %Z", &tm)) {
        fprintf(stderr, "clock: cannot format timestamp\n");
        return -1;
    }

    long up = mono.tv_sec;
    char uptime[64];
    snprintf(uptime, sizeof(uptime), "%ldd %02ld:%02ld:%02ld.%03ld", up / 86400,
             up / 3600 % 24, up / 60 % 60, up % 60, mono.tv_nsec / 1000000);
    char frame[1024];
    const char *up_label = polish ? "Czas pracy" : "Uptime";
    int n;
    if (line) {
        n = snprintf(frame, sizeof(frame), "%s%s | %s: %s%s", tty ? "\r\033[K" : "", stamp,
                     up_label, uptime, tty ? "" : "\n");
    } else {
        char rows[3][32];
        for (int i = 0; i < 3; ++i) {
            const char *const *d = digits[i];
            const char *sep = i ? " . " : "   ";
            snprintf(rows[i], sizeof(rows[i]), "%s %s %s%s %s %s%s %s", d[tm.tm_hour / 10],
                     d[tm.tm_hour % 10], sep, d[tm.tm_min / 10], d[tm.tm_min % 10], sep,
                     d[tm.tm_sec / 10], d[tm.tm_sec % 10]);
        }
        n = snprintf(frame, sizeof(frame),
                     "\033[H\033[1;37;44m  SzpontOS — %s  \033[0m\033[K\n\n"
                     "\033[1;36m    %s\n    %s\n    %s \033[1;33m.%03ld\033[0m\n\n"
                     "  \033[1;32m%s\033[0m\033[K\n"
                     "  Unix: %ld.%06ld s\033[K\n"
                     "  %s: \033[1;35m%s\033[0m\033[K\n\n"
                     "  \033[2m%s\033[0m\033[K\n",
                     polish ? "Zegar" : "Clock", rows[0], rows[1], rows[2], real.tv_nsec / 1000000,
                     stamp, (long)real.tv_sec, real.tv_nsec / 1000, up_label,
                     uptime, polish ? "Ctrl+C, aby zakończyć." : "Press Ctrl+C to exit.");
    }
    if (n < 0 || (size_t)n >= sizeof(frame)) {
        fprintf(stderr, "clock: cannot format display\n");
        return -1;
    }
    return output(frame);
}

int main(int argc, char *argv[]) {
    setlocale(LC_TIME, "");
    const char *messages = setlocale(LC_MESSAGES, "");
    bool polish = messages && !strncmp(messages, "pl", 2);
    bool line = false, utc = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-l") || !strcmp(argv[i], "--line")) {
            line = true;
        } else if (!strcmp(argv[i], "-u") || !strcmp(argv[i], "--utc")) {
            utc = true;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            return puts("Usage: clock [options]\n"
                        "  -l, --line    Display a compact continuous clock\n"
                        "  -u, --utc     Display Coordinated Universal Time (UTC)\n"
                        "  -h, --help    Show this help message") < 0;
        } else {
            fprintf(stderr, "clock: unexpected argument: %s\n", argv[i]);
            return 1;
        }
    }

    if (signal(SIGINT, stop_clock) == SIG_ERR || signal(SIGTERM, stop_clock) == SIG_ERR ||
        signal(SIGHUP, stop_clock) == SIG_ERR || signal(SIGQUIT, stop_clock) == SIG_ERR ||
        signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("clock: signal");
        return 1;
    }

    bool tty = isatty(STDOUT_FILENO);
    if (!tty) line = true;
    int failed = !line && output("\033[?25l\033[H\033[2J") < 0;
    while (!failed && !stopped) {
        if (draw_clock(utc, line, tty, polish) < 0) {
            failed = 1;
            break;
        }
        if (!stopped && usleep(50000) < 0 && errno != EINTR) {
            perror("clock: usleep");
            failed = 1;
        }
    }
    if (tty && output(line ? "\n" : "\033[0m\033[?25h\n") < 0) failed = 1;
    return failed;
}
