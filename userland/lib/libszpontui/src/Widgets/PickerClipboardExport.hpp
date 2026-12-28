#pragma once

struct PickerClipboardExport {
    bool publish{};
    X11Backend::FileFormats formats;

    int prepare(const std::vector<CollectedDocument> &documents, std::vector<CollectionIssue> &issues) {
        if (documents.empty() || issues.size() != documents.size()) return EINVAL;
        if (documents.size() > FilePicker::collection_limit) return E2BIG;
        X11Backend::FileOffer offer;
        for (size_t i = 0; i < documents.size(); ++i) {
            if (issues[i].reason) continue;
            const auto &doc = documents[i];
            const auto &file = doc.approved.file;
            // A file transfer addresses the directory entry, even when the
            // picker also checked the document at the other end of a link.
            const auto &source = file.link.inode ? file.link : file.object;
            if (!FileSelection::document_path(doc.path))
                issues[i].reason = picker_text("Invalid file list or non-local URI.");
            else if (!source.filesystem || !file.object.filesystem || !doc.approved.parent.object.filesystem)
                issues[i].reason = picker_text("Cannot verify document");
            else offer.files.push_back({doc.path, source});
        }
        // Never shorten an approved transfer. Return new issues for another
        // explicit decision, even if only one of many sources changed.
        if (!publish || offer.files.size() != documents.size()) return 0;
        static std::atomic<unsigned long> sequence{};
        offer.transaction = (static_cast<unsigned long>(getpid()) << 32) | ++sequence;
        formats = X11Backend::encode_files(offer);
        return formats.empty() ? EINVAL : 0;
    }

    bool copy() const {
        if (formats.empty()) return false;
        // The backend revokes offers when their publisher is destroyed.
        // Keep an unmapped publisher alive exactly as long as the snapshot,
        // independent of both the modal picker and its optional parent.
        auto &backend = X11Backend::instance();
        std::shared_ptr<void> publisher(backend.create_window(nullptr, {1, 1}, "File clipboard"),
            [](void *handle) { X11Backend::instance().destroy_window(handle); });
        return publisher && backend.copy_data(publisher.get(), formats, [publisher]() mutable { publisher.reset(); });
    }
};
