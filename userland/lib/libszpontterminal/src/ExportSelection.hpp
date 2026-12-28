#pragma once

#include "ExportHistory.hpp"
#include <SzpontUI/Platform/X11Backend.hpp>
#include <atomic>

namespace SzpontTerminal {

// Worker snapshot. Row numbers refer only to the originating review, never
// to indices in a newly loaded (possibly reordered) history.
struct ExportSelection {
    enum class Action { Check, Locate, Open, Copy };
    struct Item {
        size_t row;
        std::string path;
        file_version_t document, parent;
        const char *problem{};
        std::string directory{};

        // Final guard after the UI timer wakes. All path processing and
        // format conversion have already happened in the worker.
        bool current() const {
            file_version_t now{};
            return !szpont_lversion(directory.c_str(), &now) && DocumentOpen::Launch::same_object(parent, now) &&
                   parent.changes == now.changes && !szpont_lversion(path.c_str(), &now) &&
                   DocumentOpen::Launch::same_object(document, now) && document.changes == now.changes;
        }

        const char *inspect(bool refresh) {
            if (path.empty() || path.front() != '/' || path.size() >= 256 || !DocumentOpen::printable(path))
                return "Unsupported export path";
            directory = path.substr(0, std::max<size_t>(1, path.rfind('/')));
            file_version_t folder{}, file{};
            struct stat st{};
            auto epoch = szpont_tree_epoch();
            if (szpont_lversion(directory.c_str(), &folder) || szpont_lversion(path.c_str(), &file) ||
                lstat(path.c_str(), &st))
                return errno == ENOENT || errno == ENOTDIR ? "Missing or moved" : "Cannot inspect export";
            if (!S_ISREG(st.st_mode) || !DocumentOpen::Launch::same_object(document, file) ||
                document.changes != file.changes)
                return "Changed or replaced";
            if (!DocumentOpen::Launch::same_object(parent, folder)) return "Folder replaced";
            if (!refresh && parent.changes != folder.changes) return "Folder changed · V to recheck";
            if (access(path.c_str(), R_OK)) return "Not readable";
            if (epoch != szpont_tree_epoch()) return "Changed during check";
            parent = folder;
            return nullptr;
        }
    };

    Action action{};
    std::vector<Item> items;
    SzpontUI::X11Backend::FileOffer offer;
    SzpontUI::X11Backend::FileFormats formats;

    const char *prepare(const std::atomic<bool> &cancelled) {
        std::set<std::string> paths;
        bool failed = false;
        for (auto &item : items) {
            if (cancelled) return "Cancelled";
            item.problem = item.inspect(action == Action::Check);
            if (!item.problem && !paths.insert(item.path).second) item.problem = "Duplicate path";
            if (item.problem) failed = true;
            else if (action == Action::Copy) offer.files.push_back({item.path, item.document});
        }
        if (!failed && action == Action::Copy) {
            formats = SzpontUI::X11Backend::encode_files(offer);
            if (formats.empty()) return "Cannot encode file group; check duplicates or size";
        }
        return nullptr;
    }
};

} // namespace SzpontTerminal
