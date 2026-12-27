#include "Config.hpp"
#include "XdgApp.hpp"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <strings.h>
#include <sys/stat.h>
#include <tuple>
#include <X11/Xlib.h>

using namespace SzpontDesktop;

namespace {
enum ExitCode { Usage = 1, DocumentError, AssociationError, LaunchError };
constexpr const char *usage = "Usage: xdg-open [--] PATH|file:///PATH ...\n";

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// Decode only URI operands. Percent signs, '?' and '#' in paths are literal.
bool local_path(std::string_view arg, std::string &path) {
    constexpr std::string_view letters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    auto colon = arg.find(':');
    if (colon == arg.npos || !colon || letters.find(arg.front()) == letters.npos ||
        arg.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-.") != colon) {
        path = arg;
        return true;
    }
    if (colon != 4 || strncasecmp(arg.data(), "file", 4)) return false;
    arg.remove_prefix(5);
    if (arg.substr(0, 2) == "//") {
        arg.remove_prefix(2);
        auto slash = arg.find('/');
        if (slash != 0 && (slash != 9 || strncasecmp(arg.data(), "localhost", 9))) return false;
        arg.remove_prefix(slash);
    }
    if (arg.empty() || arg.front() != '/' || arg.find_first_of("?#") != arg.npos) return false;
    for (size_t i = 0; i < arg.size(); ++i) {
        if (arg[i] != '%') {
            path += arg[i];
            continue;
        }
        if (i + 2 >= arg.size()) return false;
        int hi = hex_digit(arg[i + 1]), lo = hex_digit(arg[i + 2]);
        if (hi < 0 || lo < 0 || (!hi && !lo)) return false;
        path += static_cast<char>(hi * 16 + lo);
        i += 2;
    }
    return true;
}

struct Handler {
    XdgApp app;
    size_t limit{};

    // Include every field that can change Exec expansion or the launch context
    // if the desktop entry is replaced between MIME lookups.
    auto key() const {
        return std::tie(app.id, app.desktop_file, app.exec, app.name, app.icon,
                        app.path, app.try_exec, app.terminal);
    }
};

bool resolve(const std::string &mime, Handler &handler) {
    int error = 0;
    auto &app = handler.app;
    app = XdgRegistry::default_application(mime, &error);
    if (error) {
        fprintf(stderr, "xdg-open: mimeapps.list (%s): %s\n", mime.c_str(), strerror(error));
        return false;
    }
    // The bundled file manager accepts one directory but has no MIME entry.
    if (app.id.empty() && mime == "inode/directory") {
        app.id = "szponter";
        app.exec = "/usr/bin/szponter %f";
    }
    handler.limit = app.document_batch_size();
    if (!handler.limit) {
        fprintf(stderr, "xdg-open: no usable application for %s\n", mime.c_str());
        return false;
    }
    return true;
}

struct Batch {
    const Handler *handler;
    std::vector<std::string> paths;
};
} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        fputs(usage, stdout);
        return 0;
    }
    std::map<std::string, Handler> handlers;
    std::vector<Batch> batches;
    bool options = true;
    for (int i = 1; i < argc; ++i) {
        if (options && !strcmp(argv[i], "--")) {
            options = false;
            continue;
        }
        if (options && argv[i][0] == '-') {
            fprintf(stderr, "xdg-open: unknown option '%s'; use -- before paths\n", argv[i]);
            return Usage;
        }
        std::string path;
        if (!local_path(argv[i], path)) {
            fprintf(stderr, "xdg-open: invalid or unsupported URI: %s\n", argv[i]);
            return DocumentError;
        }
        char absolute[PATH_MAX];
        struct stat st{};
        if (!realpath(path.c_str(), absolute) || stat(absolute, &st) < 0) {
            fprintf(stderr, "xdg-open: %s: %s\n", argv[i], strerror(errno));
            return DocumentError;
        }
        path = absolute;
        std::string mime;
        if (S_ISDIR(st.st_mode)) mime = "inode/directory";
        else if (S_ISREG(st.st_mode)) mime = XdgRegistry::document_type(path.substr(path.rfind('/') + 1), path);
        if (mime.empty()) {
            fprintf(stderr, "xdg-open: unsupported or unreadable document: %s\n", absolute);
            return DocumentError;
        }

        // Resolve once per type, but collect by handler in first-seen order.
        // JPEG and PNG can share one %F even with other operands in between.
        auto [it, inserted] = handlers.try_emplace(mime);
        auto &handler = it->second;
        if (inserted && !resolve(mime, handler)) return AssociationError;
        auto batch = std::find_if(batches.begin(), batches.end(), [&](const Batch &candidate) {
            return candidate.paths.size() < handler.limit && candidate.handler->key() == handler.key();
        });
        if (batch == batches.end()) batches.push_back({&handler, {std::move(path)}});
        else batch->paths.push_back(std::move(path));
    }
    if (batches.empty()) {
        fputs(usage, stderr);
        return Usage;
    }
    // Check the same DISPLAY and XAUTHORITY that execvp will inherit. A stale
    // DISPLAY would otherwise only fail after the exec status pipe closed.
    const char *display = getenv("DISPLAY");
    if (!display || !*display) {
        fputs("xdg-open: no graphical session (DISPLAY is not set)\n", stderr);
        return LaunchError;
    }
    Display *connection = XOpenDisplay(display);
    if (!connection) {
        fprintf(stderr, "xdg-open: cannot open X display %s\n", display);
        return LaunchError;
    }
    XCloseDisplay(connection);
    const auto terminal = DesktopConfig::load().terminal;
    for (const auto &batch : batches) {
        const auto &app = batch.handler->app;
        if (app.launch_documents(batch.paths, terminal, {}, XdgApp::LaunchMode::Detached) < 0) {
            fprintf(stderr, "xdg-open: cannot launch %s for %s: %s\n",
                    app.id.c_str(), batch.paths.front().c_str(), strerror(errno));
            return LaunchError;
        }
    }
    return 0;
}
