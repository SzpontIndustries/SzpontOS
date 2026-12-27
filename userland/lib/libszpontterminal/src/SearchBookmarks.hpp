#pragma once

#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace SzpontTerminal::SearchBookmarks {

constexpr size_t capacity = 32, name_limit = 80, query_limit = 4096;
constexpr const char *profile = "terminal-searches";

struct Entry {
    std::string name, query;
    bool exact{}, words{}, regex{};
    std::string id;

    bool same_search(const Entry &other) const {
        return query == other.query && exact == other.exact &&
               words == other.words && regex == other.regex;
    }
    bool operator==(const Entry &other) const {
        return id == other.id && name == other.name && same_search(other);
    }
};
using Catalog = std::vector<Entry>;

inline const Entry *identified(const Catalog &entries, const std::string &id) {
    for (const auto &e : entries) if (e.id == id) return &e;
    return nullptr;
}

inline std::string new_id() {
    unsigned char bytes[16];
    if (getentropy(bytes, sizeof(bytes))) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string id = "+";
    for (auto byte : bytes) {
        id += hex[byte >> 4];
        id += hex[byte & 15];
    }
    return id;
}

inline const Entry *named(const Catalog &entries, const std::string &name) {
    for (const auto &e : entries) if (e.name == name) return &e;
    return nullptr;
}

inline bool valid(const std::string &text, size_t limit) {
    if (text.empty() || text.size() > limit || !SzpontUI::Utf8::valid(text)) return false;
    for (unsigned char c : text) if (c < 32 || c == 127) return false;
    return true;
}

inline bool read_bytes(int fd, size_t limit, std::string &data, bool private_profile) {
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 5 || size_t(st.st_size) > limit) return false;
    if (private_profile && (st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 07777) != 0600)) return false;
    data.resize(st.st_size);
    for (size_t used = 0; used < data.size();) {
        auto n = read(fd, data.data() + used, data.size() - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        used += n;
    }
    char tail;
    ssize_t n;
    do n = read(fd, &tail, 1); while (n < 0 && errno == EINTR);
    return n == 0;
}

// Count and flags are single bytes. NUL delimiters preserve spaces and regex escapes.
inline bool decode(const std::string &data, Catalog &out, bool with_ids) {
    if (data.size() < 5) return false;
    size_t count = static_cast<unsigned char>(data[4]), pos = 5;
    if (count > capacity) return false;
    Catalog parsed;
    auto field = [&](std::string &text, size_t limit) {
        auto end = data.find('\0', pos);
        if (end == data.npos || end - pos > limit) return false;
        text = data.substr(pos, end - pos);
        pos = end + 1;
        return valid(text, limit);
    };
    while (parsed.size() < count) {
        if (pos >= data.size()) return false;
        unsigned char flags = data[pos++];
        Entry e;
        if (flags > 7 || !field(e.name, name_limit) || !field(e.query, query_limit) ||
            SzpontUI::ProfileIO::trim(e.name) != e.name) return false;
        // Two windows opening SZS1 before the first upgrade must agree on identity.
        if (!with_ids) e.id = "=" + e.name;
        else if (!field(e.id, name_limit + 1)) return false;
        if (named(parsed, e.name) || identified(parsed, e.id)) return false;
        e.exact = flags & 1;
        e.words = flags & 2;
        e.regex = flags & 4;
        parsed.push_back(std::move(e));
    }
    if (pos != data.size()) return false;
    out = std::move(parsed);
    return true;
}

inline bool load(int fd, Catalog &out) {
    std::string data;
    if (!read_bytes(fd, 5 + capacity * (5 + 2 * name_limit + query_limit), data, true)) return false;
    bool legacy = !data.compare(0, 4, "SZS1");
    return (legacy || !data.compare(0, 4, "SZS2")) && decode(data, out, !legacy);
}

inline bool encode(const Catalog &next, std::string &data, bool with_ids) {
    if (next.size() > capacity) return false;
    data = with_ids ? "SZS2" : "SZB1";
    data += char(next.size());
    for (const auto &e : next) {
        if (!valid(e.name, name_limit) || SzpontUI::ProfileIO::trim(e.name) != e.name ||
            !valid(e.query, query_limit) || named(next, e.name) != &e ||
            (with_ids && (!valid(e.id, name_limit + 1) || identified(next, e.id) != &e))) return false;
        data += char(e.exact | (e.words << 1) | (e.regex << 2));
        data += e.name;
        data += '\0';
        data += e.query;
        data += '\0';
        if (with_ids) {
            data += e.id;
            data += '\0';
        }
    }
    return true;
}

// Never replay a possibly committed rename. The locked snapshot checks the
// path and descriptor versions again after the directory durability barrier.
inline bool confirm_publication(const Catalog &expected) {
    SzpontUI::ProfileIO::ProfileFile file(profile);
    if (file.open_locked(false) != SzpontUI::ProfileRead::Loaded) return false;
    return file.snapshot([&](int fd, const std::string &path) {
        Catalog actual;
        return load(fd, actual) && actual == expected && SzpontUI::sync_parent_directory(path);
    }) == SzpontUI::ProfileRead::Loaded;
}

inline SzpontUI::ProfileSave save(Catalog &base, const Catalog &next, std::string &error) {
    std::string data;
    if (!encode(next, data, true)) {
        error = next.size() > capacity ? "Choose at most 32 bookmarks." : "Invalid or duplicate bookmark.";
        return SzpontUI::ProfileSave::Failed;
    }
    return SzpontUI::ProfileIO::publish_profile(profile, base, base, load, [&](FILE *file) {
        return fwrite(data.data(), 1, data.size(), file) == data.size();
    }, error, "Bookmarks changed in another window.");
}

} // namespace SzpontTerminal::SearchBookmarks
