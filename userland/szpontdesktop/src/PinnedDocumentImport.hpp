#pragma once

#include "LauncherCollectionImport.hpp"
#include "PinnedDocumentClipboard.hpp"

namespace SzpontDesktop {

// Both sources use the same editable rows. Only a clipboard batch has an X11 offer.
struct PinnedDocumentImport : PinnedDocumentClipboard {
    std::optional<LauncherCollectionImport::Source> source;
    std::string bytes;
    std::string root;
    file_version_t root_version{};
    bool relative_paths{};
    bool attached() const {
        if (root.empty()) return true;
        file_version_t now{};
        return !szpont_lversion(root.c_str(), &now) && DocumentLaunch::same_object(now, root_version);
    }
    enum class Issue { Clear, Invalid, Changed, TooMany } issue{};
    std::map<std::string, std::string> problems;
    bool ready() const { return offer || (source && issue == Issue::Clear); }

    Save preview_manifest(PinnedDocuments &profile, const std::atomic<bool> &cancel) {
        LauncherCollectionImport reader(*source);
        if (!reader.read_source()) {
            issue = Issue::Changed;
            return Save::Failed;
        }
        bytes = std::move(reader.bytes);
        issue = Issue::Invalid;
        if (bytes.empty() || bytes.back() != '\0') return Save::Failed;
        if (std::count(bytes.begin(), bytes.end(), '\0') > 256) {
            issue = Issue::TooMany;
            return Save::Failed;
        }
        if (profile.transact({}, {}) != Save::Saved) {
            issue = Issue::Clear;
            return Save::Failed;
        }
        auto directory_path = root.empty() ? reader.parent() : root;
        auto base = directory_path;
        if (base != "/") base += '/';
        std::string_view input(bytes);
        while (!input.empty()) {
            if (cancel) return Save::Failed;
            auto end = input.find('\0');
            if (!end || end >= PATH_MAX) return Save::Failed;
            auto record = input.substr(0, end);
            input.remove_prefix(end + 1);
            bool relative = record.front() != '/';
            relative_paths |= relative;
            while (record.substr(0, 2) == "./") record.remove_prefix(2);
            bool directory = record.empty() || record.back() == '/' || record == ".";
            while (!record.empty() && record.back() == '/') record.remove_suffix(1);
            auto &row = rows.emplace_back();
            row.path = relative && (record.empty() || record == ".") ? directory_path :
                       (relative ? base : "") + std::string(record);
            if (row.path.empty()) row.path = "/";
            if (!SzpontUI::Utf8::valid(row.path) || std::any_of(row.path.begin(), row.path.end(),
                    [](unsigned char c) { return c < 32 || c == 127; })) {
                row.path = "#" + std::to_string(rows.size());
                ++unavailable;
                continue;
            }
            auto now = PinnedDocuments::inspect(row.path);
            if (!now || (directory && !now->folder) || !PinnedDocuments::valid_label(now->label)) {
                ++unavailable;
                continue;
            }
            auto conflicts = [&](const PinnedDocuments::Entry &old) {
                if (old.file.path != row.path && !DocumentLaunch::same_object(old.file.version, now->file.version))
                    return false;
                if (old.matches(*now)) {
                    row.duplicate = true;
                    ++duplicates;
                } else {
                    problems[row.path] = old.file.path;
                    ++unavailable;
                }
                return true;
            };
            if (std::any_of(profile.entries.begin(), profile.entries.end(), conflicts) ||
                std::any_of(rows.begin(), rows.end() - 1, [&](const Row &prev) {
                    return prev.target && conflicts(*prev.target);
                })) continue;
            row.target = std::move(now);
            row.selected = true;
        }
        issue = Issue::Clear;
        if (!reader.current() || !attached()) {
            issue = Issue::Changed;
            return Save::Conflict;
        }
        return Save::Saved;
    }

    Save apply_manifest(PinnedDocuments &profile, const std::atomic<bool> &cancel) {
        if (!count() || profile.entries.size() + count() > PinnedDocuments::limit) return Save::Failed;
        LauncherCollectionImport reader(*source);
        reader.bytes = bytes;
        auto validate = [&] {
            bool valid = true;
            for (auto &row : rows) if (row.selected) {
                auto now = PinnedDocuments::inspect(row.path);
                if (!now || !row.target->matches(*now) || now->file.version.changes != row.target->file.version.changes) {
                    row.selected = false;
                    row.target.reset();
                    problems[row.path] = row.path;
                    ++unavailable;
                    valid = false;
                }
            }
            if (!reader.read_source() || !attached()) issue = Issue::Changed;
            return valid && issue == Issue::Clear && !cancel;
        };
        if (!validate()) return Save::Conflict;
        // Replacement compares the entire reviewed list under the profile lock,
        // including labels and order. Never silently merge a concurrent edit.
        auto next = profile.entries;
        for (const auto &row : rows) if (row.selected) next.push_back(*row.target);
        auto result = profile.transact(std::move(next), {}, [&](const std::string &, int) { return validate(); });
        if (result == Save::Conflict) validate();
        return result;
    }
};

} // namespace SzpontDesktop
