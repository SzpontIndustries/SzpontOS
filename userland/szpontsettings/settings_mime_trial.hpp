#pragma once

#include "settings_catalog.hpp"
#include <climits>
#include <optional>
#include <tuple>

namespace SettingsMimeTrial {
using namespace SzpontDesktop;

inline constexpr auto changed = "Application changed. Choose it again.";
inline constexpr auto unavailable = "Document changed or unavailable. Choose it again.";
inline constexpr auto conflict = "Associations changed. Refresh and review your choice.";

// A desktop ID alone does not identify the command. Also guard symlinked
// entries and replacements that leave the MIME ranking unchanged.
struct Entry {
    std::string path;
    file_version_t version{};

    static Entry capture(const std::string &name) {
        char resolved[PATH_MAX];
        Entry result;
        if (realpath(name.c_str(), resolved) && !szpont_lversion(resolved, &result.version))
            result.path = resolved;
        return result;
    }

    bool matches(const std::string &name) const {
        auto now = capture(name);
        return !path.empty() && path == now.path && DocumentLaunch::same_object(version, now.version) &&
               version.changes == now.version.changes;
    }
};

struct Approval {
    std::string id, desktop, terminal;
    Entry entry, emulator;

    bool current() const {
        return entry.matches(desktop) && (terminal.empty() || emulator.matches(terminal));
    }
};

inline auto command(const XdgApp &app) {
    return std::tie(app.id, app.desktop_file, app.application_dir, app.exec, app.name, app.icon,
                    app.path, app.try_exec, app.terminal, app.startup_class, app.mime_types);
}

struct Review {
    DocumentLaunch::File file;
    bool folder{};
    std::string account, mime, source, proposed, terminal;
    XdgRegistry::Version version;
    XdgApp current, app;
    Entry desktop, emulator;
    const char *problem{};
    int error{};
    pid_t pid{};
    uint64_t revision{};

    bool ready() const { return !problem && !app.id.empty() && !pid; }

    Approval approval() const { return {app.id, app.desktop_file, terminal, desktop, emulator}; }

    // Retain the picker's identity even on retry. A replacement needs a new pick.
    void reset(uint64_t next) {
        Review fresh;
        fresh.file = file;
        fresh.folder = folder;
        fresh.account = account;
        fresh.mime = mime;
        fresh.revision = next;
        *this = std::move(fresh);
    }

    const char *stale(const std::optional<std::string> &terminal_draft) const {
        if (account != SettingsCatalog::environment()) return conflict;
        if (!accessible()) return unavailable;
        if (!approval().current()) return changed;
        if (!terminal.empty()) {
            DesktopConfig config;
            if (terminal_draft) config.terminal = terminal_draft->empty()
                ? DesktopConfig::load("/etc/szpontdesktop.conf").terminal : *terminal_draft;
            else if (!ConfigSources().read(config)) return changed;
            if (config.terminal != terminal || !TerminalChoice::available(terminal)) return changed;
        }
        return nullptr;
    }

    bool accessible() const {
        struct stat st{};
        const auto &path = file.path;
        auto slash = path.rfind('/');
        file_version_t parent{}, token{};
        return !path.empty() && path.front() == '/' && !lstat(path.c_str(), &st) &&
               (folder ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode)) &&
               !access(path.c_str(), folder ? R_OK | X_OK : R_OK) &&
               !szpont_lversion(path.substr(0, slash ? slash : 1).c_str(), &parent) &&
               DocumentLaunch::same_object(file.parent, parent) &&
               !szpont_lversion(path.c_str(), &token) && DocumentLaunch::same_object(file.version, token) &&
               token.changes == file.version.changes;
    }
};

using Batch = std::vector<Review>;

struct Request {
    Batch samples;
    XdgRegistry::Choices drafts;
    XdgRegistry::Versions bases;
    std::map<std::string, XdgApp> selections;
    std::optional<std::string> terminal_draft;
    bool launch{};

    // A fixed draft has one effective source per recognized type. Share only
    // successful previews; launch always resolves the association again.
    using Previews = std::map<std::string, const Review *>;

    const char *inspect(Review &r, const Previews &previews) {
        auto &file = r.file;
        if (r.account != SettingsCatalog::environment()) return conflict;
        if (!launch && r.folder) {
            auto slash = file.path.rfind('/');
            if (szpont_lversion(file.path.substr(0, slash ? slash : 1).c_str(), &file.parent)) return unavailable;
        }
        if (!r.accessible()) return unavailable;
        int error = 0;
        auto name = file.path.substr(file.path.rfind('/') + 1);
        auto mime = r.folder ? "inode/directory" : XdgRegistry::document_type(name, file.path, error);
        if (error || !r.accessible() || (launch && mime != r.mime)) return unavailable;
        if (mime.empty()) return "Unsupported document type.";
        r.mime = mime;
        if (auto found = previews.find(mime); found != previews.end()) {
            const auto &group = *found->second;
            r.source = group.source;
            r.proposed = group.proposed;
            r.version = group.version;
            r.current = group.current;
            r.app = group.app;
            r.desktop = group.desktop;
            r.terminal = group.terminal;
            r.emulator = group.emulator;
            return r.stale(terminal_draft);
        }
        XdgRegistry::Version version;
        auto current = XdgRegistry::read_only_default(mime, version, error);
        if (error || !version.valid()) return "Cannot read account associations.";
        if (launch && !r.desktop.matches(r.app.desktop_file)) return changed;
        if (launch && (command(current) != command(r.current) || !version.same_association(r.version)))
            return conflict;
        r.current = std::move(current);
        r.version = version;

        // An explicit subtype wins. Never fall back around a broken draft
        // or silently test a parent in place of a usable subtype override.
        auto choice = drafts.find(mime);
        if ((choice == drafts.end() && !version.has_local_default()) ||
            (choice != drafts.end() && choice->second.empty())) {
            auto parent = XdgRegistry::document_parent(mime);
            if (!parent.empty()) {
                if (!launch) r.source = parent;
                choice = drafts.find(std::string(parent));
            }
        }
        if (choice == drafts.end() || choice->second.empty()) return "Choose an app for this type first.";
        if (launch && (r.source != choice->first || r.proposed != choice->second)) return changed;
        r.source = choice->first;
        r.proposed = choice->second;
        XdgRegistry::Version scanned;
        auto apps = XdgRegistry::scan_applications(mime, scanned, error);
        if (error || !scanned.same_association(version) || !scanned.require_profile(version)) return conflict;
        auto app = XdgRegistry::find_by_id(apps, r.proposed);
        if (!app || app->id != r.proposed) return "Unavailable or incompatible application";
        auto selected = selections.find(r.source);
        if (selected != selections.end() && command(selected->second) != command(*app)) return changed;
        if (r.source != mime) {
            XdgRegistry::read_only_default(r.source, scanned, error);
            if (error || !scanned.require_profile(version)) return conflict;
        }
        auto base = bases.find(r.source);
        if (base == bases.end() || !scanned.same_association(base->second)) return conflict;
        if (launch && command(*app) != command(r.app)) return changed;
        r.app = *app;
        if (!launch) r.desktop = Entry::capture(app->desktop_file);
        if (app->terminal) {
            DesktopConfig config;
            if (terminal_draft) config.terminal = terminal_draft->empty()
                ? DesktopConfig::load("/etc/szpontdesktop.conf").terminal : *terminal_draft;
            else if (!ConfigSources().read(config)) return "Cannot read szpontdesktop.conf.";
            if (!TerminalChoice::available(config.terminal)) return "Terminal unavailable.";
            if (launch && r.terminal != config.terminal) return changed;
            r.terminal = config.terminal;
            if (!launch) r.emulator = Entry::capture(r.terminal);
            if (!r.emulator.matches(r.terminal)) return changed;
        }
        if (command(XdgRegistry::load_entry(app->desktop_file)) != command(*app) ||
            !r.desktop.matches(app->desktop_file) || r.account != SettingsCatalog::environment()) return changed;
        if (!r.accessible()) return unavailable;
        if (launch) {
            r.pid = app->launch_documents({file}, r.terminal, {}, XdgApp::LaunchMode::Detached);
            if (r.pid < 0) {
                r.error = errno;
                if (r.error == ECANCELED) return unavailable;
                if (r.error == EILSEQ) return "Nano requires UTF-8 text.";
                return "Application launch failed.";
            }
        }
        return nullptr;
    }

    Batch run() {
        Previews previews;
        for (auto &sample : samples) {
            sample.problem = inspect(sample, previews);
            if (sample.problem) sample.pid = 0;
            else if (!launch) previews.emplace(sample.mime, &sample);
        }
        return std::move(samples);
    }
};
} // namespace SettingsMimeTrial
