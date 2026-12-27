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

bool same_object(const file_version_t &a, const file_version_t &b) {
    return a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

struct Document {
    std::string operand, path, parent, mime;
    file_version_t version{}, directory{};

    bool fail(const char *reason) const {
        fprintf(stderr, "xdg-open: %s: %s\n", operand.c_str(), reason);
        return false;
    }

    bool current() const {
        // Re-resolve the decoded operand too: a symlink may now point elsewhere.
        char absolute[PATH_MAX];
        file_version_t dir{}, file{};
        if (!realpath(operand.c_str(), absolute)) return fail(strerror(errno));
        if (path != absolute) return fail("document path changed");
        if (szpont_lversion(parent.c_str(), &dir) < 0 || szpont_lversion(path.c_str(), &file) < 0)
            return fail(strerror(errno));
        // Unrelated sibling changes do not invalidate the parent identity.
        if (!same_object(directory, dir)) return fail("parent directory changed");
        if (!same_object(version, file) || version.changes != file.changes)
            return fail("document changed");
        return true;
    }

    bool probe(std::string &type) const {
        struct stat st{};
        if (lstat(path.c_str(), &st) < 0) return fail(strerror(errno));
        if (!current()) return false;
        if (S_ISDIR(st.st_mode)) type = "inode/directory";
        else if (S_ISREG(st.st_mode)) type = XdgRegistry::document_type(path.substr(path.rfind('/') + 1), path);
        if (!current()) return false;
        return !type.empty() || fail("unsupported or unreadable document");
    }

    bool prepare() {
        char absolute[PATH_MAX];
        if (!realpath(operand.c_str(), absolute)) return fail(strerror(errno));
        path = absolute;
        parent = path.substr(0, path.rfind('/'));
        if (parent.empty()) parent = "/";
        if (szpont_lversion(parent.c_str(), &directory) < 0 || szpont_lversion(path.c_str(), &version) < 0)
            return fail(strerror(errno));
        return probe(mime);
    }
};

struct Batch {
    const Handler *handler;
    std::vector<Document> documents;

    bool validate(size_t start, size_t count, std::vector<DocumentLaunch::File> &files) const {
        files.reserve(count);
        for (size_t i = start; i < start + count; ++i) {
            const auto &doc = documents[i];
            std::string type;
            if (!doc.probe(type)) return false;
            if (type != doc.mime) return doc.fail("document type changed");
            files.push_back({doc.path, doc.version, doc.directory});
        }
        // Probing later operands can take time. Check earlier versions again.
        for (size_t i = start; i < start + count; ++i)
            if (!documents[i].current()) return false;
        return true;
    }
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
        Document doc;
        if (!local_path(argv[i], doc.operand)) {
            fprintf(stderr, "xdg-open: invalid or unsupported URI: %s\n", argv[i]);
            return DocumentError;
        }
        if (!doc.prepare()) return DocumentError;

        // Resolve once per type, but collect by handler in first-seen order.
        // JPEG and PNG can share one %F even with other operands in between.
        auto [it, inserted] = handlers.try_emplace(doc.mime);
        auto &handler = it->second;
        if (inserted && !resolve(doc.mime, handler)) {
            doc.fail("cannot resolve application");
            return AssociationError;
        }
        auto batch = std::find_if(batches.begin(), batches.end(), [&](const Batch &candidate) {
            return candidate.documents.size() < handler.limit && candidate.handler->key() == handler.key();
        });
        if (batch == batches.end()) batch = batches.insert(batch, Batch{&handler, {}});
        batch->documents.push_back(std::move(doc));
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
    size_t launched = 0;
    for (const auto &batch : batches) {
        const auto &app = batch.handler->app;
        size_t limit = batch.documents.size();
        for (size_t start = 0; start < batch.documents.size();) {
            size_t count = std::min(limit, batch.documents.size() - start);
            std::vector<DocumentLaunch::File> files;
            bool valid = batch.validate(start, count, files);
            if (valid) {
                if (app.launch_documents(files, terminal, {}, XdgApp::LaunchMode::Detached) >= 0) {
                    start += count;
                    ++launched;
                    continue;
                }
                if (errno == E2BIG && count > 1) { limit = count / 2; continue; }
                fprintf(stderr, "xdg-open: cannot launch %s for %s: %s\n",
                        app.id.c_str(), files.front().path.c_str(), strerror(errno));
            }
            if (launched) fprintf(stderr, "xdg-open: already launched %zu groups\n", launched);
            return valid ? LaunchError : DocumentError;
        }
    }
    return 0;
}
