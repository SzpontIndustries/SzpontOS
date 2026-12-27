#include "XdgApp.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <unistd.h>

using namespace SzpontDesktop;
using namespace SzpontDesktop::XdgCli;

namespace {
constexpr const char *tool = "xdg-mime";
constexpr const char *usage =
    "Usage: xdg-mime query filetype [--] PATH|file:///PATH\n"
    "       xdg-mime query default MIME\n"
    "       xdg-mime query handlers MIME   (one desktop ID per line, default first)\n"
    "       xdg-mime query origin MIME     (local or inherited)\n"
    "       xdg-mime default APPLICATION.desktop MIME...\n"
    "       xdg-mime reset MIME...         (remove local overrides)\n"
    "       xdg-mime export > FILE\n"
    "       xdg-mime import [--dry-run] < FILE\n"
    "Format (64 KiB max, LF endings): xdg-mime-v1, then one or more unique\n"
    "MIME=APPLICATION.desktop or MIME=inherit lines, then end on its own line.\n"
    "Omitted types are unchanged. Dry run shows local choices before and after.\n"
    "Exit 6: association conflict; 7: published but not synchronized.\n";

bool supported(const std::string &mime) {
    const auto &types = XdgRegistry::document_types();
    if (std::find(types.begin(), types.end(), mime) != types.end()) return true;
    fprintf(stderr, "xdg-mime: unsupported MIME type: %s\n", mime.c_str());
    return false;
}

bool valid_id(const std::string &id) {
    return !id.empty() && id.front() != '-' && id.front() != ' ' && id.back() != ' ' &&
           id.find_first_of("/;") == id.npos &&
           std::none_of(id.begin(), id.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

bool parse_id(std::string &id) {
    constexpr std::string_view suffix = ".desktop";
    return id.size() > suffix.size() && !id.compare(id.size() - suffix.size(), suffix.size(), suffix) &&
           valid_id(id.erase(id.size() - suffix.size()));
}

enum class Query { Default, Handlers, Origin };

int query(Query mode, const std::string &mime) {
    if (!supported(mime)) return AssociationError;
    XdgRegistry::Version version;
    std::vector<XdgApp> apps;
    if (int error = resolve(tool, mime, apps, mode != Query::Handlers, version)) return error;
    for (const auto &app : apps) {
        if (!valid_id(app.id)) {
            fputs("xdg-mime: invalid desktop ID in registry\n", stderr);
            return AssociationError;
        }
    }
    if (mode == Query::Origin)
        return puts(version.has_local_default() ? "local" : "inherited") < 0 ? AssociationError : 0;
    for (const auto &app : apps)
        if (puts((app.id + ".desktop").c_str()) < 0) return AssociationError;
    return 0;
}

int change_defaults(const char *application, int count, char **types) {
    std::string id;
    if (application) {
        id = application;
        if (!parse_id(id)) {
            fputs("xdg-mime: expected an application ID ending in .desktop\n", stderr);
            return Usage;
        }
    }
    XdgRegistry::Choices choices;
    XdgRegistry::Versions versions;
    for (int i = 0; i < count; ++i) {
        const std::string mime = types[i];
        if (!supported(mime)) return AssociationError;
        // Keep the first snapshot even if a type occurs more than once.
        if (!choices.emplace(mime, id).second) continue;
        if (!application) {
            // A stale override must be removable even with no usable handler.
            if (int error = XdgRegistry::read_version(mime, versions[mime]))
                return registry_error(tool, mime, error);
            continue;
        }
        std::vector<XdgApp> apps;
        if (int error = resolve(tool, mime, apps, false, versions[mime])) return error;
        if (!select_app(tool, mime, apps, id)) return AssociationError;
    }
    return report_update(tool, XdgRegistry::update_defaults(choices, versions));
}

constexpr size_t max_bytes = 64 * 1024;
constexpr std::string_view header = "xdg-mime-v1\n", trailer = "end\n";

int output(const std::string &data) {
    if (fwrite(data.data(), 1, data.size(), stdout) != data.size() || fflush(stdout)) {
        fputs("xdg-mime: cannot write output\n", stderr);
        return AssociationError;
    }
    return 0;
}

bool local_choice(const XdgRegistry::Version &version, std::string &id) {
    return version.stored_default(id) && (id.empty() || parse_id(id));
}

std::string display(const std::string &id) {
    return id.empty() ? "inherit" : id + ".desktop";
}

int export_defaults() {
    std::string data(header);
    XdgRegistry::Version base;
    for (const auto &mime : XdgRegistry::document_types()) {
        XdgRegistry::Version version;
        if (int error = XdgRegistry::read_version(mime, version)) return registry_error(tool, mime, error);
        if (!base.valid()) base = version;
        else if (!version.require_profile(base)) return registry_error(tool, mime, EAGAIN);
        std::string id;
        if (!local_choice(version, id)) {
            fprintf(stderr, "xdg-mime: cannot export multiple or malformed defaults for %s\n", mime.c_str());
            return AssociationError;
        }
        data += mime + "=" + display(id) + "\n";
        if (data.size() + trailer.size() > max_bytes) {
            fputs("xdg-mime: export exceeds 64 KiB\n", stderr);
            return AssociationError;
        }
    }
    data += trailer;
    return output(data);
}

int read_choices(XdgRegistry::Choices &choices) {
    std::string data;
    char buffer[4096];
    for (;;) {
        ssize_t n = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            perror("xdg-mime: read import");
            return AssociationError;
        }
        if (!n) break;
        if (data.size() + n > max_bytes) {
            fputs("xdg-mime: import exceeds 64 KiB\n", stderr);
            return AssociationError;
        }
        data.append(buffer, n);
    }
    // The mandatory trailer also detects truncation at a record boundary.
    std::string_view rest(data);
    if (rest.size() <= header.size() + trailer.size() || rest.substr(0, header.size()) != header ||
        rest.substr(rest.size() - trailer.size()) != trailer ||
        std::any_of(rest.begin(), rest.end(), [](unsigned char c) { return (c < 32 && c != '\n') || c == 127; })) {
        fputs("xdg-mime: invalid or incomplete xdg-mime-v1 input\n", stderr);
        return Usage;
    }
    rest.remove_prefix(header.size());
    rest.remove_suffix(trailer.size());
    for (unsigned line = 2; !rest.empty(); ++line) {
        auto end = rest.find('\n');
        auto eq = rest.substr(0, end).find('=');
        if (end == rest.npos || eq == rest.npos || !eq) {
            fprintf(stderr, "xdg-mime: malformed record on line %u\n", line);
            return Usage;
        }
        std::string mime(rest.substr(0, eq)), id(rest.substr(eq + 1, end - eq - 1));
        if (!supported(mime)) return AssociationError;
        if (id == "inherit") id.clear();
        else if (!parse_id(id)) {
            fprintf(stderr, "xdg-mime: invalid desktop ID on line %u\n", line);
            return Usage;
        }
        if (!choices.emplace(mime, id).second) {
            fprintf(stderr, "xdg-mime: duplicate MIME type on line %u: %s\n", line, mime.c_str());
            return Usage;
        }
        rest.remove_prefix(end + 1);
    }
    return 0;
}

int import_defaults(bool preview) {
    // Pin the profile before potentially blocking on a producer on stdin.
    XdgRegistry::Version base;
    const auto &first = XdgRegistry::document_types().front();
    if (int error = XdgRegistry::read_version(first, base)) return registry_error(tool, first, error);
    XdgRegistry::Choices choices;
    if (int error = read_choices(choices)) return error;
    XdgRegistry::Versions versions;
    std::string changes;
    for (const auto &[mime, id] : choices) {
        auto &version = versions[mime];
        int error = 0;
        auto apps = XdgRegistry::scan_applications(mime, version, error);
        if (error || !version.require_profile(base)) return registry_error(tool, mime, error ? error : EAGAIN);
        if (!id.empty() && !select_app(tool, mime, apps, id)) return AssociationError;
        if (preview) {
            std::string old;
            bool single = local_choice(version, old);
            if (single && old == id) continue;
            changes += mime + ": " + (single ? display(old) : "[multiple or malformed]");
            if (single && !old.empty() && !version.has_local_default()) changes += " (unavailable)";
            changes += " -> " + display(id) + "\n";
        }
    }
    if (preview) return output(changes.empty() ? "No changes.\n" : changes);
    return report_update(tool, XdgRegistry::update_defaults(choices, versions));
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        fputs(usage, stdout);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "export")) return export_defaults();
    if (argc >= 2 && !strcmp(argv[1], "import")) {
        if (argc == 2) return import_defaults(false);
        if (argc == 3 && !strcmp(argv[2], "--dry-run")) return import_defaults(true);
    }
    if (argc >= 4 && !strcmp(argv[1], "query")) {
        if (argc == 4 && !strcmp(argv[2], "default")) return query(Query::Default, argv[3]);
        if (argc == 4 && !strcmp(argv[2], "handlers")) return query(Query::Handlers, argv[3]);
        if (argc == 4 && !strcmp(argv[2], "origin")) return query(Query::Origin, argv[3]);
        if (!strcmp(argv[2], "filetype") && (argc == 4 || (argc == 5 && !strcmp(argv[3], "--")))) {
            Document doc(tool);
            if (!doc.prepare(argv[argc - 1])) return DocumentError;
            return puts(doc.mime.c_str()) < 0 ? DocumentError : 0;
        }
    }
    if (argc >= 4 && !strcmp(argv[1], "default")) return change_defaults(argv[2], argc - 3, argv + 3);
    if (argc >= 3 && !strcmp(argv[1], "reset")) return change_defaults(nullptr, argc - 2, argv + 2);
    fputs(usage, stderr);
    return Usage;
}
