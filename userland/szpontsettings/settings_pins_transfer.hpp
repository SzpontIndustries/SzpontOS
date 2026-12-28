#pragma once

#include "XdgApp.hpp"
#include <SzpontSession/session_settings.h>
#include <SzpontUI/Theme/Theme.hpp>
#include <algorithm>
#include <map>
#include <sys/stat.h>

namespace SettingsPins {
using SzpontDesktop::XdgRegistry;
using Issue = XdgRegistry::DefaultIssue;

struct Entry {
    std::string path;
    file_version_t version{};

    bool same(const Entry &other) const {
        return path == other.path && session_same_version(&version, &other.version);
    }

    bool matches(const SzpontDesktop::XdgApp *app) const {
        file_version_t now{};
        return app && app->desktop_file == path && !szpont_lversion(path.c_str(), &now) &&
               session_same_version(&version, &now);
    }
};

// A lower-priority entry with the same ID must not silently replace the
// application the user reviewed. Scan the menu again for Exec/TryExec too.
struct Guard {
    std::map<std::string, Entry> entries;

    std::string changed() const {
        if (entries.empty()) return {};
        auto menu = XdgRegistry::scan_applications();
        for (const auto &[id, entry] : entries) {
            auto app = XdgRegistry::find_by_id(menu, id);
            if (!app || app->id != id || !entry.matches(app)) return id;
        }
        return {};
    }
};

struct Row {
    std::string original, target; // empty target means explicitly skipped
};

struct Preview {
    std::vector<Row> rows;
    std::vector<SzpontDesktop::XdgApp> menu;
    std::map<std::string, Entry> available;
    std::map<std::string, Issue> issues;

    void scan() {
        available.clear();
        issues.clear();
        // The observer follows XDG precedence, including nested application
        // directories. Only consult masked files for diagnostics, never launch.
        std::vector<std::pair<std::string, std::string>> directories;
        std::string root;
        menu = XdgRegistry::scan_menu([&](const std::string &dir) {
            if (root.empty() || dir.compare(0, root.size() + 1, root + "/") != 0) root = dir;
            auto prefix = dir == root ? std::string{} : dir.substr(root.size() + 1) + "/";
            std::replace(prefix.begin(), prefix.end(), '/', '-');
            directories.emplace_back(dir, prefix);
            return true;
        });
        for (const auto &app : menu) {
            Entry entry{app.desktop_file};
            if (SzpontUI::PinIntent::valid_id(app.id) && !szpont_lversion(entry.path.c_str(), &entry.version))
                available.emplace(app.id, entry);
        }
        for (const auto &row : rows) for (const auto &id : {row.original, row.target}) {
            if (id.empty() || available.count(id) || issues.count(id)) continue;
            auto &issue = issues[id];
            issue = Issue::MissingDesktop;
            for (const auto &[dir, prefix] : directories) {
                if (id.compare(0, prefix.size(), prefix)) continue;
                auto path = dir + "/" + id.substr(prefix.size()) + ".desktop";
                struct stat st{};
                if (lstat(path.c_str(), &st)) continue;
                auto app = XdgRegistry::load_entry(path);
                if (app.hidden || app.no_display) issue = Issue::Hidden;
                else if (app.name.empty() || app.exec.empty()) issue = Issue::InvalidDesktop;
                else issue = Issue::ProgramUnavailable;
                break;
            }
        }
    }

    bool used(const std::string &id) const {
        return std::any_of(rows.begin(), rows.end(), [&](const Row &row) { return row.target == id; });
    }

    Guard guard() const {
        Guard result;
        for (const auto &row : rows) {
            auto it = available.find(row.target);
            if (it != available.end()) result.entries.insert(*it);
        }
        return result;
    }
};
} // namespace SettingsPins
