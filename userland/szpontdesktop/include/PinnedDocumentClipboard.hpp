#pragma once

#include "PinnedDocuments.hpp"
#include <SzpontUI/Widgets/FileSelection.hpp>
#include <memory>

namespace SzpontDesktop {

struct PinnedDocumentClipboard {
    using Save = PinnedDocuments::Save;
    using Offer = SzpontUI::X11Backend::SelectionData;
    struct Row {
        std::string path;
        std::optional<PinnedDocuments::Entry> target;
        bool duplicate{}, selected{};
    };
    std::shared_ptr<const Offer> offer;
    std::vector<Row> rows;
    std::optional<SzpontUI::FileSelection::Error> error;
    size_t duplicates{}, unavailable{};
    bool full{};

    Save preview(PinnedDocuments &profile) {
        SzpontUI::FileSelection files;
        error = SzpontUI::FileSelection::decode(*offer, 256, files);
        if (error || profile.transact({}, {}) != Save::Saved) return Save::Failed;
        duplicates = files.duplicates;
        for (size_t i = 0; i < files.files.size(); ++i) {
            const auto &source = files.files[i];
            auto &row = rows.emplace_back();
            row.path = source.path;
            auto now = PinnedDocuments::inspect(source.path);
            auto old = std::find_if(profile.entries.begin(), profile.entries.end(), [&](const auto &pin) {
                return pin.file.path == source.path;
            });
            if (!now || (source.version.filesystem &&
                (!DocumentLaunch::same_object(source.version, now->file.version) ||
                 source.version.changes != now->file.version.changes)) ||
                (!files.parents.empty() && !DocumentLaunch::same_object(files.parents[i], now->file.parent)) ||
                (old != profile.entries.end() && !old->matches(*now))) {
                ++unavailable;
            } else if (old != profile.entries.end()) {
                row.duplicate = true;
                ++duplicates;
            } else {
                row.target = std::move(now);
                row.selected = true;
            }
        }
        return Save::Saved;
    }

    size_t count() const {
        return std::count_if(rows.begin(), rows.end(), [](const Row &row) { return row.selected; });
    }

    Save apply(PinnedDocuments &profile, const std::function<bool()> &owner_current) {
        PinnedDocuments::List additions;
        for (const auto &row : rows) if (row.selected) additions.push_back(*row.target);
        if (additions.empty()) return Save::Failed;
        bool stale = false;
        auto result = profile.transact({}, additions, [&](const std::string &, int) {
            if (!owner_current()) {
                stale = true;
                return false;
            }
            for (const auto &item : additions) {
                auto now = PinnedDocuments::inspect(item.file.path);
                if (!now || !now->matches(item) || now->file.version.changes != item.file.version.changes) {
                    stale = true;
                    return false;
                }
            }
            return true;
        }, &full);
        return stale ? Save::Conflict : result;
    }
};

} // namespace SzpontDesktop
