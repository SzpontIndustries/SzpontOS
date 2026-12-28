#pragma once

// Freeze the worker's second read for the export panel. The display groups
// hits by document and abbreviates coordinates, so it cannot supply records.
void CollectionEdit::save_positions(const PickerViewProfile &profile, Reader reader,
        const std::vector<PickerCollectionImport::Hit> &hits, size_t prefix) {
    if (!profile.attached() || !current_import(reader)) return;
    documents.clear();
    std::vector<size_t> indices(inputs.size() - prefix);
    for (size_t i = prefix; i < inputs.size(); ++i) {
        if (!inputs[i].included) continue;
        indices[i - prefix] = documents.size();
        documents.push_back(inputs[i].doc);
    }
    if (documents.empty()) {
        error = picker_text("Select documents to transfer.");
        return;
    }
    // Keep every contributing alias as a dependency, but emit the approved
    // representative spelling for all hits of the same document.
    for (const auto &[path, alias] : import.aliases)
        if (inputs[prefix + alias.document].included) documents.push_back({path, alias.approved});
    for (const auto &hit : hits)
        if (inputs[prefix + hit.document].included)
            import.export_hits.push_back({indices[hit.document], hit.line, hit.column});
    import.snapshot.clear();
    import.aliases.clear();
    import.invalid.clear();
    error.clear();
    state = ProfileSave::Saved;
}
