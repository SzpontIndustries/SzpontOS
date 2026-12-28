#pragma once

#include "SearchBookmarks.hpp"
#include <algorithm>

namespace SzpontTerminal::SearchBookmarks {

// SZB1 carries only search definitions. A little-endian CRC-32 covers the
// header and every record, including flags and field terminators.
inline uint32_t checksum(const std::string &bytes) {
    uint32_t crc = 0xffffffffu;
    for (unsigned char byte : bytes) {
        crc ^= byte;
        for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
    }
    return ~crc;
}

inline bool pack(const Catalog &entries, std::string &bytes) {
    if (entries.empty() || !encode(entries, bytes, false)) return false;
    auto crc = checksum(bytes);
    for (int i = 0; i < 32; i += 8) bytes += char(crc >> i);
    return true;
}

constexpr size_t transfer_limit = 9 + capacity * (3 + name_limit + query_limit);
inline bool unpack_bytes(std::string bytes, Catalog &entries) {
    if (bytes.size() > transfer_limit || bytes.size() < 9 ||
        bytes.compare(0, 4, "SZB1") || !bytes[4]) return false;
    uint32_t crc = 0;
    for (int i = 0; i < 4; ++i) {
        crc = (crc << 8) | static_cast<unsigned char>(bytes.back());
        bytes.pop_back();
    }
    if (checksum(bytes) != crc || !decode(bytes, entries, false)) return false;
    for (auto &entry : entries) entry.id.clear();
    return true;
}

inline bool unpack(int fd, Catalog &entries) {
    std::string bytes;
    return read_bytes(fd, transfer_limit, bytes, false) && unpack_bytes(std::move(bytes), entries);
}

struct Transfer {
    Catalog source;
    struct Choice {
        bool selected{};
        std::string rename;
    };
    std::vector<Choice> choices;
    size_t row{}, offset{}, existing_offset{};
    bool importing{}, editing{};

    Transfer(Catalog records, bool importing, size_t row = 0)
        : source(std::move(records)), choices(source.size()), row(row), importing(importing) {
        if (!importing) choices[row].selected = true;
    }

    size_t count() const {
        return std::count_if(choices.begin(), choices.end(), [](const Choice &c) { return c.selected; });
    }

    bool available(const Catalog &current, const std::string &name) const {
        if (!valid(name, name_limit) || named(current, name) || named(source, name)) return false;
        for (size_t i = 0; i < choices.size(); ++i)
            if (i != row && choices[i].selected && choices[i].rename == name) return false;
        return true;
    }

    // Only an explicit replacement retains a local identity. New definitions
    // must not alias a bookmark from another account during a later rebase.
    bool collect(Catalog &next, std::string &target) const {
        for (size_t i = 0; i < choices.size(); ++i) {
            if (!choices[i].selected) continue;
            auto entry = source[i];
            if (importing) {
                if (!choices[i].rename.empty()) entry.name = choices[i].rename;
                if (auto old = named(next, entry.name)) {
                    target = entry.id = old->id;
                    next[old - next.data()] = std::move(entry);
                    continue;
                }
                target = entry.id = new_id();
                if (target.empty() || identified(next, target)) return false;
            }
            next.push_back(std::move(entry));
        }
        return true;
    }
};

} // namespace SzpontTerminal::SearchBookmarks
