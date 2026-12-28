#pragma once

#include "PinnedDocumentRelocation.hpp"
#include "SearchCollectionExport.hpp"

namespace SzpontDesktop {

struct PinnedDocumentExport {
    using Writer = SearchCollectionExport;
    using Result = Writer::Result;
    using State = PinnedDocumentRelocation::State;
    PinnedDocuments profile;
    std::vector<PinnedDocumentRelocation::Row> rows;
    std::string base;
    file_version_t base_version{};
    Result result{Result::Failed};
    bool frozen{}, profile_changed{};

    size_t count() const {
        return std::count_if(rows.begin(), rows.end(), [](const auto &r) { return r.selected; });
    }
    bool ready() const {
        return !profile_changed && count() && std::none_of(rows.begin(), rows.end(), [](const auto &r) {
            return r.selected && r.state != State::Available;
        });
    }
    std::string common_parent() const {
        std::string root;
        for (size_t i = 0; i < rows.size(); ++i) if (rows[i].selected) {
            const auto &path = profile.entries[i].file.path;
            if (root.empty()) root = path.substr(0, std::max<size_t>(1, path.rfind('/')));
            while (path == root || !PinnedDocumentRelocation::under(path, root))
                root.resize(std::max<size_t>(1, root.rfind('/')));
        }
        return root;
    }
    bool unchanged() {
        auto live = profile;
        profile_changed = live.transact({}, {}) != PinnedDocuments::Save::Saved || live.entries != profile.entries;
        return !profile_changed;
    }
    void preview() {
        rows.resize(profile.entries.size());
        for (size_t i = 0; i < rows.size(); ++i) {
            const auto &pin = profile.entries[i];
            auto &row = rows[i];
            const auto &path = pin.file.path;
            row.target = PinnedDocuments::inspect(path);
            row.state = !row.target ? State::Missing : !pin.matches(*row.target) ? State::Replaced :
                !base.empty() && (path == base || !PinnedDocumentRelocation::under(path, base)) ? State::Outside : State::Available;
            // Szponter encodes both types as plain paths. The base itself
            // cannot be represented by a nonempty descendant record.
            row.path = base.empty() || row.state != State::Available ? path :
                path.substr(base == "/" ? 1 : base.size() + 1);
        }
        result = unchanged() ? Result::Ready : Result::Stale;
    }
    Result save(const SzpontUI::FilePicker::SaveTarget &target) {
        if (!ready() || !unchanged()) return Result::Stale;
        std::vector<DocumentLaunch::File> files;
        std::vector<Writer::Entry> entries;
        for (const auto &row : rows) if (row.selected) {
            for (const auto &file : files)
                if (DocumentLaunch::same_object(file.version, row.target->file.version)) return Result::Alias;
            files.push_back(row.target->file);
            entries.push_back({Writer::State::Included, row.path});
        }
        Writer writer(0, std::move(files));
        writer.entries = std::move(entries);
        writer.base = base;
        writer.base_version = base_version;
        writer.target = target;
        writer.result = Result::Ready;
        writer.validate_pins = [this] {
            if (!unchanged()) return false;
            for (auto &row : rows) if (row.selected) {
                const auto &pin = *row.target;
                auto now = PinnedDocuments::inspect(pin.file.path);
                // Staging inside a selected directory changes its contents.
                if (!now || !pin.matches(*now) || (!pin.folder &&
                    pin.file.version.changes != now->file.version.changes)) {
                    row.state = now ? State::Replaced : State::Missing;
                    return false;
                }
            }
            return true;
        };
        Writer::run(&writer);
        return writer.result;
    }
};

} // namespace SzpontDesktop
