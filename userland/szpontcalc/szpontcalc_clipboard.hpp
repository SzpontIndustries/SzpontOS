/* Read-only worksheet selections from the X11 clipboard.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_watch.hpp"
#include <SzpontUI/Widgets/FileSelection.hpp>
#include <cstdlib>
#include <limits.h>

namespace CalcDocument {

// Run on the worksheet worker. Pin unversioned local URIs here, before
// loading any sheet. Native copies and cuts must retain their original IDs.
inline std::string clipboard_sheets(const SzpontUI::X11Backend::SelectionData &data,
                                    std::vector<SzpontUI::FilePicker::OpenFile> &files) {
    using SzpontUI::FileSelection;
    FileSelection selection;
    if (auto error = FileSelection::decode(data, 256, selection))
        return *error == FileSelection::Error::TooMany ? Msg::copy_at_most_256_worksheets()
                                                        : Msg::invalid_file_selection_or_non();

    std::vector<SzpontUI::FilePicker::OpenFile> checked;
    checked.reserve(selection.files.size());
    for (size_t i = 0; i < selection.files.size(); ++i) {
        auto &source = selection.files[i];
        auto &path = source.path;
        char resolved[PATH_MAX];
        if (path.size() >= sizeof(resolved) || !realpath(path.c_str(), resolved) || path != resolved)
            return Msg::choose_an_accessible_local_file() + path;
        // The shared importer handles both regular files and directory scans.
        // Preserve the clipboard's identity checks before handing it either.
        file_version_t parent{}, file{};
        if (szpont_lversion(folder(path).c_str(), &parent) || szpont_lversion(path.c_str(), &file))
            return Msg::cannot_read_worksheet() + path;
        if ((source.version.filesystem && (!same(source.version, file) || source.version.changes != file.changes)) ||
            (!selection.parents.empty() && !same(selection.parents[i], parent)))
            return Msg::file_or_folder_changed_copy() + path;
        checked.push_back({std::move(path), file, parent});
    }
    files = std::move(checked);
    return {};
}

} // namespace CalcDocument
