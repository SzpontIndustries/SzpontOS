#include "Config.hpp"
#include "XdgApp.hpp"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <set>
#include <string_view>
#include <strings.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <X11/Xlib.h>

using namespace SzpontDesktop;

namespace {
enum ExitCode { Usage = 1, DocumentError, AssociationError, LaunchError, Cancelled,
                Conflict, PublishedUnsynced, PartialLaunch };
constexpr const char *usage =
    "Usage: xdg-open [--list | --query | --reset | --choose | --app ID] [--remember] [--] PATH|file:///PATH ...\n"
    "  --list       List compatible applications per MIME type (* = default)\n"
    "  --query      Print MIME type and default application ID\n"
    "  --reset      Remove account overrides without opening documents\n"
    "  --choose     Choose once per MIME type on the controlling terminal\n"
    "  --app ID     Open once with a compatible desktop ID\n"
    "  --remember   Save --choose or --app selections for this account\n";

enum class Mode { Open, List, Query, Reset, Choose, App };
struct Options {
    Mode mode{Mode::Open};
    bool remember{};
    std::string id;
    std::vector<const char *> operands;
    std::vector<DocumentLaunch::File> approved;
    bool folder{};

    bool parse(int argc, char **argv) {
        if (DocumentLaunch::present(argc, argv)) {
            // The launcher checksums the action and one absolute document path
            // together. Never retry a damaged request as ordinary CLI input.
            if (argc != 4) return false;
            folder = !strcmp(argv[2], DocumentLaunch::containing_folder);
            if ((!folder && strcmp(argv[2], "--")) ||
                !DocumentLaunch::decode(argc, argv, 3, DocumentLaunch::opener, approved)) return false;
            operands.push_back(argv[3]);
            return true;
        }
        bool options = true;
        for (int i = 1; i < argc; ++i) {
            std::string_view arg(argv[i]);
            if (!options || arg.empty() || arg.front() != '-') operands.push_back(argv[i]);
            else if (arg == "--") options = false;
            else if (arg == "--remember" && !remember) remember = true;
            else if (mode != Mode::Open) return false;
            else if (arg == "--list") mode = Mode::List;
            else if (arg == "--query") mode = Mode::Query;
            else if (arg == "--reset") mode = Mode::Reset;
            else if (arg == "--choose") mode = Mode::Choose;
            else if (arg == "--app" && ++i < argc) {
                mode = Mode::App;
                id = argv[i];
                if (id.size() >= 8 && id.compare(id.size() - 8, 8, ".desktop") == 0) id.resize(id.size() - 8);
                if (id.empty() || id.front() == '-' || id.find_first_of("/;\r\n") != id.npos) return false;
            } else return false;
        }
        return !operands.empty() && (!remember || mode == Mode::Choose || mode == Mode::App);
    }
};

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
    std::vector<XdgApp> candidates;
    size_t count{};

    // Include every field that can change Exec expansion or the launch context
    // if the desktop entry is replaced between MIME lookups.
    static auto key(const XdgApp &app) {
        return std::tie(app.id, app.desktop_file, app.exec, app.name, app.icon,
                        app.path, app.try_exec, app.terminal, app.startup_class);
    }
};

int registry_error(const std::string &mime, int error) {
    fprintf(stderr, "xdg-open: XDG applications and preferences (%s): %s\n", mime.c_str(),
            error == EAGAIN ? "changed during lookup; retry" : strerror(error));
    return error == EAGAIN ? Conflict : AssociationError;
}

// The registry returns eligible handlers in default-first order. Capture the
// version in that same scan so a later prompt cannot silently rebase a choice.
int resolve(const std::string &mime, std::vector<XdgApp> &apps, bool only_default,
            XdgRegistry::Version &version) {
    int error = 0;
    // Keep the concrete MIME key even when the first candidate is inherited.
    // Query, launch and the chooser use the same ranked snapshot.
    apps = XdgRegistry::scan_applications(mime, version, error);
    if (error) return registry_error(mime, error);
    // The bundled file manager accepts one directory but has no MIME entry.
    if (apps.empty() && mime == "inode/directory") {
        auto &app = apps.emplace_back();
        app.id = "szponter";
        app.name = "Szponter";
        app.exec = "/usr/bin/szponter %f";
    }
    if (only_default && apps.size() > 1) apps.resize(1);
    if (apps.empty()) {
        fprintf(stderr, "xdg-open: no usable application for %s\n", mime.c_str());
        return AssociationError;
    }
    return 0;
}

std::string printable(std::string text) {
    for (char &c : text) if (static_cast<unsigned char>(c) < 32 || c == 127) c = '?';
    return text;
}

int choose(int tty, const std::string &mime, Handler &handler) {
    if (dprintf(tty, "%s (%zu documents)\n", mime.c_str(), handler.count) < 0) return AssociationError;
    const auto &apps = handler.candidates;
    for (size_t i = 0; i < apps.size(); ++i) {
        const auto &app = apps[i];
        if (dprintf(tty, " %c %zu. %s [%s]%s\n", i ? ' ' : '*', i + 1, printable(app.name).c_str(),
                    printable(app.id).c_str(), app.terminal ? " (terminal)" : "") < 0) return AssociationError;
    }
    for (;;) {
        if (dprintf(tty, "Choose 1-%zu (0, q or Enter to cancel): ", apps.size()) < 0) return AssociationError;
        char line[32];
        size_t n = 0;
        bool invalid = false;
        for (;;) {
            char c;
            ssize_t got = read(tty, &c, 1);
            if (!got || (got < 0 && errno == EINTR)) return Cancelled;
            if (got < 0) { perror("xdg-open: /dev/tty"); return AssociationError; }
            if (c == '\n' || c == '\r') break;
            if (!c || n == sizeof(line) - 1) invalid = true;
            else line[n++] = c;
        }
        if (invalid) continue;
        line[n] = 0;
        if (!n || !strcmp(line, "q") || !strcmp(line, "Q") || !strcmp(line, "0")) return Cancelled;
        char *end;
        errno = 0;
        auto number = strtoul(line, &end, 10);
        if (!errno && !*end && line[0] >= '0' && line[0] <= '9' && number && number <= apps.size()) {
            handler.app = apps[number - 1];
            return 0;
        }
    }
}

struct Document {
    std::string operand, path, parent, mime;
    file_version_t version{}, directory{};
    bool approved{}, folder{};

    int invalid() const { return approved ? DocumentLaunch::stale_result : DocumentError; }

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
        if (approved && access(path.c_str(), R_OK)) return fail(strerror(errno));
        if (szpont_lversion(path.c_str(), &file) < 0 || szpont_lversion(parent.c_str(), &dir) < 0)
            return fail(strerror(errno));
        // Unrelated sibling changes do not invalidate the parent identity.
        if (!DocumentLaunch::same_object(directory, dir)) return fail("parent directory changed");
        if (!DocumentLaunch::same_object(version, file) || version.changes != file.changes)
            return fail("document changed");
        return true;
    }

    bool probe(std::string &type) const {
        struct stat st{};
        if (lstat(path.c_str(), &st) < 0) return fail(strerror(errno));
        if (!current()) return false;
        if (approved && !S_ISREG(st.st_mode)) return fail("expected a regular search result");
        if (folder || S_ISDIR(st.st_mode)) type = "inode/directory";
        else if (S_ISREG(st.st_mode)) {
            int error;
            type = XdgRegistry::document_type(path.substr(path.rfind('/') + 1), path, error);
            if (error) return fail(error == EAGAIN ? "document changed during MIME detection" : strerror(error));
        }
        return current();
    }

    bool prepare(const Options &options) {
        if (!options.approved.empty()) {
            const auto &file = options.approved.front();
            approved = true;
            folder = options.folder;
            path = file.path;
            parent = path.substr(0, path.rfind('/'));
            version = file.version;
            directory = file.parent;
            if (parent.empty() || path.size() >= 256 || path != operand) return fail("invalid search result");
            return probe(mime);
        }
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

    int validate(size_t start, size_t count, Mode mode, std::vector<DocumentLaunch::File> *files = nullptr) const {
        std::set<std::string> types;
        for (size_t i = start; i < start + count; ++i) {
            const auto &doc = documents[i];
            std::string type;
            if (!doc.probe(type)) return doc.invalid();
            if (type != doc.mime) {
                doc.fail("document type changed");
                return doc.invalid();
            }
            types.insert(type);
            if (files && doc.folder) {
                // Only project to the directory for Exec. Keep validating the
                // original document through the final handler lookup below.
                auto grandparent = doc.parent.substr(0, doc.parent.rfind('/'));
                file_version_t outer{};
                if (szpont_lversion(grandparent.empty() ? "/" : grandparent.c_str(), &outer))
                    return doc.invalid();
                files->push_back({doc.parent, doc.directory, outer});
            } else if (files) files->push_back({doc.path, doc.version, doc.directory});
        }
        // A shared %F/%U entry must still be eligible for every type in this exec.
        for (const auto &mime : types) {
            if (mode == Mode::Reset) break;
            std::vector<XdgApp> apps;
            XdgRegistry::Version version;
            if (int error = resolve(mime, apps, mode == Mode::Open, version)) return error;
            if (std::none_of(apps.begin(), apps.end(), [&](const auto &app) {
                return Handler::key(app) == Handler::key(handler->app);
            })) {
                fprintf(stderr, "xdg-open: application %s changed or unavailable for %s\n",
                        handler->app.id.c_str(), mime.c_str());
                return Conflict;
            }
        }
        // Probing later operands can take time. Check earlier versions again.
        for (size_t i = start; i < start + count; ++i)
            if (!documents[i].current()) return documents[i].invalid();
        return 0;
    }
};

int validate_selection(const std::vector<Batch> &batches, Mode mode) {
    for (const auto &batch : batches)
        if (int error = batch.validate(0, batch.documents.size(), mode)) return error;
    for (const auto &batch : batches)
        for (const auto &doc : batch.documents) if (!doc.current()) return doc.invalid();
    return 0;
}

int publish(const std::vector<Batch> &batches, Mode mode, const XdgRegistry::Choices &choices,
            const XdgRegistry::Versions &versions) {
    if (int error = validate_selection(batches, mode)) return error;
    // The registry may block on another writer and fsync the staged list.
    // Check again under the registry lock, before the guarded rename.
    int rejected = 0;
    auto result = XdgRegistry::update_defaults(choices, versions, [&](const auto &, const auto &) {
        rejected = validate_selection(batches, mode);
        return rejected ? ECANCELED : 0;
    });
    if (rejected) return rejected;
    using Update = XdgRegistry::UpdateStatus;
    switch (result.status) {
    case Update::Conflict:
        fprintf(stderr, "xdg-open: association conflict for %s; retry with current settings\n", result.mime.c_str());
        return Conflict;
    case Update::PublishedUnsynced:
        fprintf(stderr, "xdg-open: defaults published but synchronization failed: %s\n", strerror(result.error));
        return PublishedUnsynced;
    case Update::Indeterminate:
        fprintf(stderr, "xdg-open: cannot verify publication; check mimeapps.list before retrying: %s\n", strerror(result.error));
        return AssociationError;
    case Update::Failed:
        fprintf(stderr, "xdg-open: cannot update mimeapps.list: %s\n", strerror(result.error));
        return AssociationError;
    case Update::Published:
    case Update::Unchanged:
        return 0;
    }
    return AssociationError;
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        fputs(usage, stdout);
        return 0;
    }
    Options options;
    if (!options.parse(argc, argv)) {
        if (DocumentLaunch::present(argc, argv)) {
            fputs("xdg-open: invalid search result; search again\n", stderr);
            return DocumentLaunch::stale_result;
        }
        fputs(usage, stderr);
        return Usage;
    }
    const auto mode = options.mode;
    const bool persist = options.remember || mode == Mode::Reset;
    std::vector<Document> documents;
    std::map<std::string, Handler> handlers;
    std::vector<std::string> types;
    for (auto operand : options.operands) {
        auto &doc = documents.emplace_back();
        if (!local_path(operand, doc.operand)) {
            fprintf(stderr, "xdg-open: invalid or unsupported URI: %s\n", operand);
            return DocumentError;
        }
        if (!doc.prepare(options)) return doc.invalid();
        if (doc.mime.empty()) {
            doc.fail("unsupported or unreadable document");
            return DocumentError;
        }
        if (!handlers[doc.mime].count++) types.push_back(doc.mime);
    }

    XdgRegistry::Versions versions;
    XdgRegistry::Choices choices;
    // Snapshot all types before the first prompt, including later groups.
    for (const auto &mime : types) {
        auto &handler = handlers.at(mime);
        auto &apps = handler.candidates;
        const auto &supported = XdgRegistry::document_types();
        if (persist && std::find(supported.begin(), supported.end(), mime) == supported.end()) {
            fprintf(stderr, "xdg-open: account overrides unsupported for %s\n", mime.c_str());
            return AssociationError;
        }
        if (mode == Mode::Reset) {
            if (int error = XdgRegistry::read_version(mime, versions[mime])) return registry_error(mime, error);
            choices[mime] = {};
            continue;
        }
        if (int error = resolve(mime, apps, mode == Mode::Open || mode == Mode::Query, versions[mime])) return error;
        if (mode == Mode::App) {
            auto found = std::find_if(apps.begin(), apps.end(), [&](const auto &app) { return app.id == options.id; });
            if (found == apps.end()) {
                fprintf(stderr, "xdg-open: %s is not available for %s\n", options.id.c_str(), mime.c_str());
                return AssociationError;
            }
            handler.app = *found;
        } else handler.app = apps.front();
    }
    if (mode == Mode::List || mode == Mode::Query || mode == Mode::Choose)
        for (const auto &doc : documents) if (!doc.current()) return doc.invalid();
    if (mode == Mode::List || mode == Mode::Query) {
        for (const auto &mime : types) {
            const auto &handler = handlers.at(mime);
            if (mode == Mode::Query) printf("%s\t%s\n", mime.c_str(), printable(handler.app.id).c_str());
            else for (const auto &app : handler.candidates)
                printf("%s\t%c\t%s\t%s%s\n", mime.c_str(), app.id == handler.app.id ? '*' : '-',
                       printable(app.id).c_str(), printable(app.name).c_str(), app.terminal ? " (terminal)" : "");
        }
        return 0;
    }
    if (mode == Mode::Choose) {
        int tty = open("/dev/tty", O_RDWR | O_CLOEXEC);
        if (tty < 0) { perror("xdg-open: /dev/tty"); return AssociationError; }
        int error = 0;
        for (const auto &mime : types) if ((error = choose(tty, mime, handlers.at(mime)))) break;
        close(tty);
        if (error == Cancelled) fputs("xdg-open: cancelled\n", stderr);
        if (error) return error;
    }

    // Preserve operand order when different MIME types share one %F/%U.
    std::vector<Batch> batches;
    for (auto &doc : documents) {
        auto &handler = handlers.at(doc.mime);
        if (options.remember) choices[doc.mime] = handler.app.id;
        const auto limit = mode == Mode::Reset ? documents.size() : handler.app.document_batch_size();
        auto batch = std::find_if(batches.begin(), batches.end(), [&](const Batch &candidate) {
            return candidate.documents.size() < limit && Handler::key(candidate.handler->app) == Handler::key(handler.app);
        });
        if (batch == batches.end()) batch = batches.insert(batch, Batch{&handler, {}});
        batch->documents.push_back(std::move(doc));
    }
    if (mode == Mode::Reset) return publish(batches, mode, choices, versions);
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
    if (options.remember) {
        if (int error = publish(batches, mode, choices, versions)) return error;
    } else if (batches.size() > 1) {
        // Reject a stale selection before launching the first group.
        if (int error = validate_selection(batches, mode)) return error;
    }
    size_t launched = 0;
    for (const auto &batch : batches) {
        const auto &app = batch.handler->app;
        size_t limit = batch.documents.size();
        for (size_t start = 0; start < batch.documents.size();) {
            size_t count = std::min(limit, batch.documents.size() - start);
            std::vector<DocumentLaunch::File> files;
            int error = batch.validate(start, count, mode, &files);
            if (!error) {
                if (app.launch_documents(files, terminal, {}, XdgApp::LaunchMode::Detached) >= 0) {
                    start += count;
                    ++launched;
                    continue;
                }
                if (errno == E2BIG && count > 1) { limit = count / 2; continue; }
                fprintf(stderr, "xdg-open: cannot launch %s for %s: %s\n",
                        app.id.c_str(), files.front().path.c_str(), strerror(errno));
                error = LaunchError;
            }
            if (options.remember) fputs("xdg-open: account defaults already saved\n", stderr);
            if (!launched) return error;
            fprintf(stderr, "xdg-open: already launched %zu groups; remaining documents not opened\n", launched);
            return PartialLaunch;
        }
    }
    return 0;
}
