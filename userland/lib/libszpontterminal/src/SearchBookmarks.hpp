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

    bool operator==(const Entry &other) const {
        return name == other.name && query == other.query && exact == other.exact &&
               words == other.words && regex == other.regex;
    }
};
using Catalog = std::vector<Entry>;

inline const Entry *named(const Catalog &entries, const std::string &name) {
    for (const auto &e : entries) if (e.name == name) return &e;
    return nullptr;
}

inline bool valid(const std::string &text, size_t limit) {
    if (text.empty() || text.size() > limit || !SzpontUI::Utf8::valid(text)) return false;
    for (unsigned char c : text) if (c < 32 || c == 127) return false;
    return true;
}

// Count and flags are single bytes. NUL delimiters preserve spaces and regex escapes.
inline bool load(int fd, Catalog &out) {
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
        (st.st_mode & 07777) != 0600 || st.st_size < 5 ||
        size_t(st.st_size) > 5 + capacity * (3 + name_limit + query_limit)) return false;
    std::string data(st.st_size, '\0');
    for (size_t used = 0; used < data.size();) {
        auto n = read(fd, data.data() + used, data.size() - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        used += n;
    }
    size_t count = static_cast<unsigned char>(data[4]), pos = 5;
    if (data.compare(0, 4, "SZS1") || count > capacity) return false;
    auto field = [&](std::string &text, size_t limit) {
        auto end = data.find('\0', pos);
        if (end == data.npos || end - pos > limit) return false;
        text = data.substr(pos, end - pos);
        pos = end + 1;
        return valid(text, limit);
    };
    while (out.size() < count) {
        if (pos >= data.size()) return false;
        unsigned char flags = data[pos++];
        Entry e;
        if (flags > 7 || !field(e.name, name_limit) || !field(e.query, query_limit) ||
            SzpontUI::ProfileIO::trim(e.name) != e.name) return false;
        if (named(out, e.name)) return false;
        e.exact = flags & 1;
        e.words = flags & 2;
        e.regex = flags & 4;
        out.push_back(std::move(e));
    }
    return pos == data.size();
}

inline SzpontUI::ProfileSave save(Catalog &base, const Catalog &next, std::string &error) {
    if (next.size() > capacity) {
        error = "Choose at most 32 bookmarks.";
        return SzpontUI::ProfileSave::Failed;
    }
    std::string data = "SZS1";
    data += char(next.size());
    for (const auto &e : next) {
        data += char(e.exact | (e.words << 1) | (e.regex << 2));
        data += e.name;
        data += '\0';
        data += e.query;
        data += '\0';
    }
    return SzpontUI::ProfileIO::publish_profile(profile, base, base, load, [&](FILE *file) {
        return fwrite(data.data(), 1, data.size(), file) == data.size();
    }, error, "Bookmarks changed in another window.");
}

} // namespace SzpontTerminal::SearchBookmarks
