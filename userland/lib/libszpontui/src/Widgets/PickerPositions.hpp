#pragma once

// One bounded read per revision and one decode per interpretation, including hard links.
// Never approve a prefix when the rest of the text could invalidate the codec.
void PickerCollectionImport::verify_positions(std::vector<Record> &rows, std::vector<Hit> &hits) {
    constexpr size_t document_limit = 4 * 1024 * 1024;
    size_t budget = 64 * 1024 * 1024;
    std::vector<std::vector<Hit *>> grouped(rows.size());
    for (auto &hit : hits) grouped[hit.document].push_back(&hit);
    for (size_t i = 0; i < rows.size(); ++i) {
        if (cancelled()) return;
        auto &row = rows[i];
        auto &group = grouped[i];
        const auto &file = row.approved.file;
        auto reject = [&](Hit::State state) {
            for (auto hit : group) if (hit->state == Hit::Unchecked) hit->state = state;
            if (!row.issue) row.issue = state == Hit::Stale ? EAGAIN : EINVAL;
        };
        if (row.issue) { reject(Hit::Unreadable); continue; }
        bool pending = false;
        for (auto hit : group) {
            if (versioned && !picker_revision(hit->expected, file.object)) hit->state = Hit::Stale;
            else pending = true;
        }
        if (!pending) { reject(Hit::Stale); continue; }
        if (file.size < 0 || size_t(file.size) > std::min(budget, document_limit)) {
            reject(Hit::Limit);
            continue;
        }
        auto epoch = szpont_tree_epoch();
        PickerCollectionJournal::Stage input{open(row.resolved.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
        if (input.fd < 0) { reject(Hit::Unreadable); continue; }
        auto same = [&] {
            struct stat st{};
            file_version_t held{};
            return !fstat(input.fd, &st) && S_ISREG(st.st_mode) && st.st_size == file.size &&
                   !fversion(input.fd, &held) && held.filesystem && picker_revision(held, file.object);
        };
        if (!same()) { reject(Hit::Stale); continue; }
        std::string bytes(size_t(file.size), '\0');
        budget -= bytes.size();
        size_t at = 0;
        while (at < bytes.size()) {
            if (cancelled()) return;
            auto got = read(input.fd, bytes.data() + at, std::min<size_t>(65536, bytes.size() - at));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) break;
            at += got;
        }
        if (at != bytes.size()) { reject(Hit::Unreadable); continue; }
        if (!same() || !input.finish() || epoch != szpont_tree_epoch()) { reject(Hit::Stale); continue; }

        std::string_view data(bytes);
        bool le = data.substr(0, 2) == "\xff\xfe", be = data.substr(0, 2) == "\xfe\xff";
        bool utf8 = data.substr(0, 3) == "\xef\xbb\xbf";
        const std::string detected = le ? "UTF-16LE" : be ? "UTF-16BE" : "UTF-8";
        data.remove_prefix(le || be ? 2 : utf8 ? 3 : 0);
        std::map<std::string, std::vector<Hit *>> interpretations;
        for (auto hit : group) if (hit->state == Hit::Unchecked) {
            const auto &codec = hit->declared.empty() ? detected : hit->declared;
            interpretations[codec].push_back(hit);
        }
        auto decode = [&](const std::string &encoding, const std::vector<Hit *> &candidates) {
            if ((le || be || utf8) && detected != encoding) return false;
            if (encoding == "UTF-8" && !Utf8::valid(data)) return false;
            using Codec = DocumentPreview::Encoding;
            auto codec = encoding == "Windows-1250" ? Codec::Windows : encoding == "ISO-8859-2" ? Codec::Latin2 : Codec::Auto;
            bool wide = encoding == "UTF-16LE" || encoding == "UTF-16BE";
            std::u32string text;
            text.reserve(data.size() / (wide ? 2 : 1));
            bool cr = false;
            auto used = DocumentPreview::scalars(data, false, wide, encoding == "UTF-16LE", codec, [&](unsigned cp) {
                if (!cr || cp != '\n') text += cp == '\r' ? '\n' : cp == '\t' ? ' ' : cp;
                cr = cp == '\r';
            });
            if (used == data.npos) return false;

            // Sort references only. The original stream order and literal fields
            // remain authoritative for export, even for repeated coordinates.
            std::map<std::pair<size_t, size_t>, std::vector<Hit *>> locations;
            for (auto hit : candidates) {
                hit->encoding = encoding;
                locations[{strtoull(hit->line.c_str(), nullptr, 10), strtoull(hit->column.c_str(), nullptr, 10)}].push_back(hit);
            }
            size_t line = 1, start = 0, end = text.find('\n');
            for (auto &[point, matches] : locations) {
                while (line < point.first && end != text.npos) {
                    start = end + 1;
                    end = text.find('\n', start);
                    ++line;
                }
                size_t stop = std::min(end, text.size()), offset = point.second - 1;
                if (line != point.first || offset > stop - start) {
                    for (auto hit : matches) hit->state = Hit::Outside;
                    continue;
                }
                size_t pos = start + offset;
                std::string context = offset > 16 ? "…" : "";
                for (size_t j = pos - std::min<size_t>(16, offset); j < pos; ++j) context += Utf8::encode(text[j]);
                context += pos == stop ? "[↵]" : "[" + Utf8::encode(text[pos]) + "]";
                for (size_t j = pos + 1; j < stop && j <= pos + 24; ++j) context += Utf8::encode(text[j]);
                if (stop > pos + 25) context += "…";
                for (auto hit : matches) {
                    hit->state = Hit::Current;
                    hit->context = context;
                }
            }
            return true;
        };
        bool valid = false;
        for (auto &[encoding, candidates] : interpretations) {
            if (cancelled()) return;
            if (!decode(encoding, candidates)) {
                for (auto hit : candidates) hit->state = Hit::InvalidText;
                continue;
            }
            for (auto hit : candidates) if (hit->state == Hit::Current) {
                valid = true;
                hit->review = interpretations.size() > 1;
                hit->included = !row.collision && !hit->review;
            }
        }
        if (!valid) row.issue = EINVAL;
    }
}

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
    for (size_t i = 0; i < hits.size(); ++i) {
        const auto &hit = import.reviewed_hits[i];
        if (!hit.included || !inputs[prefix + hit.document].included) continue;
        import.export_hits.push_back(hit);
        import.export_hits.back().document = indices[hit.document];
    }
    import.reviewed_hits.clear();
    import.snapshot.clear();
    import.aliases.clear();
    import.invalid.clear();
    error.clear();
    state = ProfileSave::Saved;
}
