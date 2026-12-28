#pragma once

#include "szpontedit_save_batch.hpp"
#include <SzpontUI/Core/TextLimits.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <algorithm>
#include <cstring>

namespace SzpontEdit::BatchJournal {

// BAT2 keeps the BAT1 prefix per item. Lengths delimit binary disk data,
// logical UTF-8 and the complete per-newline map, including conversion flags.
struct Extension {
    size_t image{}, destination{};
    file_version_t parent{}, staged{};
    // Optional intents keep the original BAT2 layout and Record::target snapshot.
    static constexpr unsigned long uncertain = 1, recreate = 2, split = 4, recheck = 8;
    static constexpr unsigned long known = uncertain | recreate | split | recheck;
    unsigned long flags{};
};

struct Image {
    size_t before, text, interpretation, sync;
};

inline std::string freeze(const Document &doc, const Buffer &buffer) {
    Image h{doc.saved.size(), buffer.text.size(), size_t(doc.baseline.encoding),
            doc.publication_barrier ? 2UL : size_t(doc.sync_pending)};
    std::string data(reinterpret_cast<const char *>(&h), sizeof(h));
    data += doc.saved;
    data += buffer.text;
    data += buffer.metadata();
    return data;
}

inline bool thaw(const SaveBatch::Entry &entry, Recovery &draft) {
    std::string_view data(entry.image);
    Image h{};
    if (data.size() < sizeof(h)) return false;
    std::memcpy(&h, data.data(), sizeof(h));
    data.remove_prefix(sizeof(h));
    if (h.before > SzpontUI::max_text_bytes || h.text > SzpontUI::max_text_bytes ||
        h.interpretation > size_t(Encoding::Utf16RawBE) || h.sync > 2 || data.size() < h.before + h.text + 2) return false;
    auto &doc = draft.document;
    doc.saved = data.substr(0, h.before);
    if (!doc.baseline.decode(doc.saved, Encoding(h.interpretation))) return false;
    auto &buffer = draft.buffer;
    buffer.text = data.substr(h.before, h.text);
    data.remove_prefix(h.before + h.text);
    if (data[1] < '0' || data[1] > '0' + 15 || data.size() > h.text + 2) return false;
    buffer.restore_metadata(data);
    const auto &base = entry.record.target;
    doc.path = entry.path;
    doc.parent = base.parent;
    doc.version = base.version;
    auto &id = doc.identity;
    id.st_dev = base.device;
    id.st_ino = base.inode;
    id.st_mode = base.mode;
    id.st_uid = base.uid;
    id.st_gid = base.gid;
    id.st_nlink = base.links;
    id.st_size = h.before;
    id.st_mtim = base.modified;
    id.st_ctim = base.changed;
    doc.recovered = true;
    doc.sync_pending = h.sync != 0;
    doc.publication_barrier = h.sync == 2;
    return buffer.text.find('\r') == std::string::npos && buffer.endings.find_first_not_of("LWC") == std::string::npos &&
           buffer.endings.size() == size_t(std::count(buffer.text.begin(), buffer.text.end(), '\n')) &&
           SzpontUI::Utf8::valid(buffer.text);
}

} // namespace SzpontEdit::BatchJournal
