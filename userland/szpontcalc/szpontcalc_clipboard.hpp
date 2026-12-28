/* Read-only worksheet selections from the X11 clipboard.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_watch.hpp"
#include <SzpontUI/Widgets/FileSelection.hpp>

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
        // Keep original approvals even on mismatch. An unavailable URI gets
        // an engaged, zero token so prepare cannot silently accept a new file.
        file_version_t parent{}, file = source.version;
        if (!selection.parents.empty()) parent = selection.parents[i];
        else if (szpont_lversion(folder(path).c_str(), &parent)) parent = {};
        if (!file.filesystem && szpont_lversion(path.c_str(), &file)) file = {};
        checked.push_back({std::move(path), file, parent});
    }
    files = std::move(checked);
    return {};
}

} // namespace CalcDocument
