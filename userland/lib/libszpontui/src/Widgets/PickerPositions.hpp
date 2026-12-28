#pragma once

// Re-read the pinned report on the worker. Rows are grouped for display only;
// never reconstruct record order or coordinates from the preview strings.
void CollectionEdit::save_positions(const PickerViewProfile &profile, Reader reader,
        const std::vector<PickerCollectionImport::Hit> &hits, size_t prefix) {
    PickerExportPlan plan;
    plan.target = output;
    error = picker_text("Choose a new absolute .positions0 filename.");
    if (!PickerCollectionImport::positions(output) || plan.inspect(profile, {}) || plan.destination.filesystem) return;
    size_t bytes = 0;
    for (const auto &hit : hits) {
        const auto &row = inputs[prefix + hit.document];
        if (!row.included) continue;
        auto record = row.doc.path + '\0' + hit.line + '\0' + hit.column;
        bytes += record.size() + 1;
        if (bytes > PickerCollectionImport::max_report_bytes) {
            error = picker_text("Empty or oversized positions0 report (512 KiB maximum).");
            return;
        }
        plan.records.push_back(std::move(record));
    }
    if (plan.records.empty()) {
        error = picker_text("Select documents to transfer.");
        return;
    }
    PickerExportPlan::Stage stage;
    auto fail = [&](int rc) { error = picker_text("Cannot export: ") + picker_error(rc); };
    if (int rc = stage.prepare(plan)) return fail(rc);
    plan.writing = true;
    auto epoch = szpont_tree_epoch();
    if (!current_import(reader)) return;
    if (int rc = plan.inspect(profile, {})) return fail(rc);
    file_version_t held{};
    if (!profile.attached() || fversion(stage.dir, &held) || !picker_revision(plan.parent, held)) return fail(EAGAIN);
    if (szpont_publish_sibling(stage.name.c_str(), output.c_str(), &stage.token, nullptr, &held, epoch)) return fail(errno);
    stage.name.clear();
    state = PickerExportPlan::sync(stage.dir) ? ProfileSave::PublishedUnsynced : ProfileSave::Saved;
    error.clear();
}
