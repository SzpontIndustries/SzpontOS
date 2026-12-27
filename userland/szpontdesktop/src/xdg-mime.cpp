#include "XdgApp.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>

using namespace SzpontDesktop;
using namespace SzpontDesktop::XdgCli;

namespace {
constexpr const char *tool = "xdg-mime";
constexpr const char *usage =
    "Usage: xdg-mime query filetype [--] PATH|file:///PATH\n"
    "       xdg-mime query default MIME\n"
    "       xdg-mime default APPLICATION.desktop MIME...\n"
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

int query_default(const std::string &mime) {
    if (!supported(mime)) return AssociationError;
    XdgRegistry::Version version;
    std::vector<XdgApp> apps;
    if (int error = resolve(tool, mime, apps, true, version)) return error;
    const auto &id = apps.front().id;
    if (!valid_id(id)) {
        fputs("xdg-mime: invalid desktop ID in registry\n", stderr);
        return AssociationError;
    }
    return puts((id + ".desktop").c_str()) < 0 ? AssociationError : 0;
}

int set_defaults(std::string id, int count, char **types) {
    constexpr std::string_view suffix = ".desktop";
    if (id.size() <= suffix.size() || id.compare(id.size() - suffix.size(), suffix.size(), suffix) ||
        !valid_id(id.erase(id.size() - suffix.size()))) {
        fputs("xdg-mime: expected an application ID ending in .desktop\n", stderr);
        return Usage;
    }
    XdgRegistry::Choices choices;
    XdgRegistry::Versions versions;
    for (int i = 0; i < count; ++i) {
        const std::string mime = types[i];
        if (!supported(mime)) return AssociationError;
        // Keep the first snapshot even if a type occurs more than once.
        if (!choices.emplace(mime, id).second) continue;
        std::vector<XdgApp> apps;
        if (int error = resolve(tool, mime, apps, false, versions[mime])) return error;
        if (!select_app(tool, mime, apps, id)) return AssociationError;
    }
    return report_update(tool, XdgRegistry::update_defaults(choices, versions));
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        fputs(usage, stdout);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "query")) {
        if (argc == 4 && !strcmp(argv[2], "default")) return query_default(argv[3]);
        if (!strcmp(argv[2], "filetype") && (argc == 4 || (argc == 5 && !strcmp(argv[3], "--")))) {
            Document doc(tool);
            if (!doc.prepare(argv[argc - 1])) return DocumentError;
            return puts(doc.mime.c_str()) < 0 ? DocumentError : 0;
        }
    }
    if (argc >= 4 && !strcmp(argv[1], "default")) return set_defaults(argv[2], argc - 3, argv + 3);
    fputs(usage, stderr);
    return Usage;
}
