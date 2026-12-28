#pragma once

// Use the collection journal's manifest walker for transient transfers too.
// Only directory approvals survive the preview; confirmation never enumerates
// again or silently includes a newly discovered path.
struct PickerProjectScan {
    using Import = PickerCollectionImport;
    Import::Folders folders;

    template<class Job, class Reader, class Explain>
    int scan(Job &job, const FileSelection &selection, const std::atomic<uint64_t> &generation,
             Reader reader, Explain explain) {
        Import::Transfer transfer{generation, job.generation};
        Import walker;
        walker.transfer = &transfer;
        walker.expand = true;
        walker.filter = job.filter;
        std::vector<Import::Record> rows;
        auto skip = [&](const std::string &path, const char *reason) {
            job.skipped_files.push_back({std::string(picker_text("Skipped: ")) + reason,
                                         PickerCollectionExport::display(path), ":file"});
        };
        for (size_t i = 0; i < selection.files.size(); ++i) {
            const auto &[path, token] = selection.files[i];
            if (!CollectionRelocation::safe(path) || path == "/") {
                skip(path, picker_text("Invalid or oversized path"));
                continue;
            }
            auto parent = selection.parents.empty() ? file_version_t{} : selection.parents[i];
            auto [it, fresh] = transfer.sources.emplace(path, Import::Transfer::Source{token, parent});
            if (!fresh && (!picker_revision(it->second.file, token) || !PickerIdentity::same(it->second.parent, parent))) {
                job.failure = picker_text("Changed since copying");
                return EAGAIN;
            }
            rows.push_back({path, path});
        }

        // Explicit files first, then breadth-first, byte-sorted children.
        // Rejected children count toward the same budget as matching files.
        std::string error;
        if (!walker.scan_files(rows, reader, error)) {
            if (walker.cancelled()) return ECANCELED;
            job.failure = picker_text("File or folder changed. Select again.");
            return EAGAIN;
        }
        if (walker.limited) {
            job.failure = picker_text("Scan limit reached (2048 entries, 128 folders, 16 levels). Narrow the list and preview again.");
            return EOVERFLOW;
        }
        folders = std::move(walker.folders);
        auto existing = std::move(job.documents);
        job.documents.clear();
        for (auto &row : rows) {
            if (walker.cancelled()) return ECANCELED;
            if (row.issue) {
                skip(row.resolved, row.issue == ELOOP ? picker_text("Symbolic link blocked.") : explain(row.issue));
                continue;
            }
            if (!FileSelection::document_path(row.resolved)) {
                skip(row.resolved, picker_text("Invalid or oversized path"));
                continue;
            }
            auto prior = std::find_if(existing.begin(), existing.end(), [&](const auto &doc) {
                return doc.path == row.resolved || PickerIdentity::same(doc.approved.file.object, row.approved.file.object);
            });
            if (prior != existing.end()) {
                if (Import::same_alias_revision(prior->approved.file, row.approved.file)) {
                    ++job.duplicates;
                    skip(row.resolved, picker_text("Document already collected."));
                } else skip(row.resolved, picker_text("File changed"));
                continue;
            }
            job.documents.push_back({std::move(row.resolved), row.approved});
        }
        for (const auto &item : walker.skipped) {
            if (!strcmp(item.reason, "Duplicate") || !strcmp(item.reason, "Alias")) ++job.duplicates;
            skip(item.path, picker_text(item.reason));
        }
        return 0;
    }
};

struct PickerProjectReview : PickerClipboard {
    void on_paint(Painter &p) override {
        PickerClipboard::on_paint(p);
        if (!multiple || copying || documents.empty() || !list->is_enabled()) return;
        auto button = cancel->bounds();
        if (button.x <= ui_px(24)) return;
        const auto &theme = current_theme();
        p.draw_text({ui_px(12), button.y, button.x - ui_px(24), button.height},
                    picker_text("Ctrl+click: toggle · Shift: range · Ctrl+A: all"),
                    theme.caption_font(), theme.text_secondary());
    }
};
