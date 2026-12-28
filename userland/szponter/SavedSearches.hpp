#pragma once

#include "Locale.hpp"
#include "SearchFilters.hpp"

#include "SzponterSession.hpp"
#include <SzpontUI/Core/Utf8.hpp>

namespace Szponter::SavedSearches {

constexpr size_t max_query = 1024, max_entries = 128;
constexpr char profile[] = "szponter-searches";

struct Definition {
    Session::Directory base;
    std::string query;
    bool contents{}, exact{}, hidden{};
    SearchFilters filters;

    bool operator==(const Definition &other) const {
        return base.path == other.base.path && base.matches(other.base.identity) &&
               query == other.query && contents == other.contents && exact == other.exact && hidden == other.hidden &&
               filters == other.filters;
    }
};
using Catalog = std::map<std::string, Definition>;

inline bool valid_text(const std::string &s, size_t limit) {
    return !s.empty() && s.size() <= limit && s.find('\0') == s.npos &&
           s.find_first_of("\r\n") == s.npos && s.find_first_not_of(" \t") != s.npos && SzpontUI::Utf8::valid(s);
}

inline bool valid_base(const std::string &path) {
    if (!Session::valid(path)) return false;
    auto components = path + '/';
    return path.find("//") == path.npos && components.find("/./") == path.npos &&
           components.find("/../") == path.npos;
}

// Length prefixes keep arbitrary directory bytes separate from UTF-8 input.
// SQB1 uses HOME-relative hints (empty for external folders), never local identities.
inline std::string encode_catalog(const Catalog &entries, bool portable = false) {
    std::string bytes = portable ? "SQB1" : "SQS1";
    auto put = [&](unsigned long v, int count) {
        while (count--) { bytes.push_back(char(v)); v >>= 8; }
    };
    put(entries.size(), 2);
    for (const auto &[name, d] : entries) {
        for (auto s : {&name, &d.query, &d.base.path}) {
            put(s->size(), 2);
            bytes += *s;
        }
        if (!portable) {
            auto id = d.base.identity;
            put(id.filesystem, 8); put(id.inode, 8); put(id.generation, 8);
        }
        if (!d.filters.valid()) return {};
        put(d.contents | (d.exact << 1) | (d.hidden << 2) | (d.filters.active() << 3), 1);
        if (d.filters.active()) {
            for (auto s : {&d.filters.minimum, &d.filters.maximum, &d.filters.modified}) {
                put(s->size(), 1);
                bytes += *s;
            }
        }
    }
    return bytes;
}

inline bool write_catalog(FILE *stream, const Catalog &entries) {
    auto bytes = encode_catalog(entries);
    return !bytes.empty() && fwrite(bytes.data(), 1, bytes.size(), stream) == bytes.size();
}

constexpr size_t catalog_limit = 6 + max_entries * (128 + max_query + 255 + 31 + 3 + 19 + 19 + 22);
inline bool decode_catalog(const std::string &bytes, Catalog &out, bool portable = false) {
    if (bytes.size() < 6 || bytes.size() > catalog_limit || bytes.compare(0, 4, portable ? "SQB1" : "SQS1")) return false;
    size_t pos = 4;
    auto get = [&](int count) {
        unsigned long value = 0;
        for (int i = 0; i < count; ++i)
            value |= static_cast<unsigned long>(static_cast<unsigned char>(bytes[pos++])) << (8 * i);
        return value;
    };
    Catalog decoded;
    auto count = get(2);
    if (count > max_entries) return false;
    while (count--) {
        Definition d;
        std::string name;
        for (auto s : {&name, &d.query, &d.base.path}) {
            if (bytes.size() - pos < 2) return false;
            auto length = get(2);
            if (length > bytes.size() - pos) return false;
            s->assign(bytes, pos, length);
            pos += length;
        }
        if (bytes.size() - pos < (portable ? 1u : 25u) || !valid_text(name, 128) || !valid_text(d.query, max_query) ||
            (!(portable && d.base.path.empty()) && !valid_base(d.base.path))) return false;
        if (!portable) d.base.identity = {get(8), get(8), get(8), 0};
        auto flags = get(1);
        d.contents = flags & 1; d.exact = flags & 2; d.hidden = flags & 4;
        if (flags & 8) {
            for (auto s : {&d.filters.minimum, &d.filters.maximum, &d.filters.modified}) {
                if (pos == bytes.size()) return false;
                auto length = get(1);
                if (length > bytes.size() - pos) return false;
                s->assign(bytes, pos, length);
                pos += length;
            }
            if (!d.filters.active() || !d.filters.valid()) return false;
        }
        if (flags > 15 || (!portable && !Session::usable(d.base.identity)) || !decoded.emplace(name, std::move(d)).second) return false;
    }
    if (pos != bytes.size()) return false;
    out.swap(decoded);
    return true;
}

inline bool load(int fd, Catalog &out) {
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_size < 6 ||
        size_t(st.st_size) > catalog_limit) return false;
    std::string bytes(st.st_size, '\0');
    for (size_t pos = 0; pos < bytes.size();) {
        auto n = read(fd, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        pos += n;
    }
    return decode_catalog(bytes, out);
}

struct Job {
    enum Action { Load, Save, Remove, Rebind } action{Load};
    std::string original, name;
    Message message;
    Definition expected, proposed;
    Catalog entries;
    pthread_t thread{};
    std::atomic<bool> done{};
    bool loaded{};

    void execute() {
        using namespace SzpontUI;
        if (action == Load) {
            ProfileRead state;
            entries = ProfileIO::read_profile<Catalog>(profile, {}, load, &state);
            loaded = state == ProfileRead::Loaded || state == ProfileRead::Missing;
            if (!loaded) message = tr("Cannot read saved searches. Close and retry.", "Nie można odczytać wyszukiwań. Zamknij i ponów.");
            return;
        }
        Catalog next;
        std::string error;
        auto result = ProfileIO::update_profile(profile, entries, load, [&](Catalog &current) {
            // Merge unrelated edits, but never overwrite a renamed or replaced row.
            if (!original.empty()) {
                auto it = current.find(original);
                if (it == current.end() || !(it->second == expected)) return ProfileSave::Conflict;
                current.erase(it);
            }
            if (action != Remove) {
                if (current.count(name)) { message = tr("Name already in use.", "Nazwa zajęta."); return ProfileSave::Conflict; }
                if (current.size() >= max_entries) { message = tr("Saved search limit reached.", "Limit zapisanych wyszukiwań."); return ProfileSave::Failed; }
                if ((original.empty() || action == Rebind) && !Session::confirm(proposed.base, true)) {
                    message = tr("Folder changed or unavailable. Reopen it first.", "Katalog zmieniony lub niedostępny. Otwórz go ponownie.");
                    return ProfileSave::Failed;
                }
                current.emplace(name, proposed);
            }
            next = std::move(current);
            return ProfileSave::Saved;
        }, [&](FILE *f) { return write_catalog(f, next); }, error);
        if (message.empty()) message = std::move(error);
        loaded = result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced;
        if (result == ProfileSave::PublishedUnsynced) message = tr("Published, but disk sync failed. Durability unconfirmed.", "Opublikowano, ale synchronizacja nie powiodła się. Trwałość niepotwierdzona.");
        else if (result == ProfileSave::Indeterminate) message = tr("Save uncertain. Reopen to check. ", "Zapis niepewny. Otwórz ponownie, aby sprawdzić. ") + message;
        else if (!loaded && message.empty()) message = tr("Search changed elsewhere. Reopen the panel.", "Wyszukiwanie zmienione gdzie indziej. Otwórz panel ponownie.");
    }

    static void *run(void *arg) {
        auto &job = *static_cast<Job *>(arg);
        job.execute();
        job.done = true;
        return nullptr;
    }
};

} // namespace Szponter::SavedSearches
