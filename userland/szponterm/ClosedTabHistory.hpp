#pragma once

#include <cstdio>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace SzponTerm {

// Independent of live tab IDs and session layouts. In particular there is no
// title, launch request or process state in a history record.
struct ClosedTab {
    std::string path;
    file_version_t identity{};
    int position{};
    uint64_t generation{}, id{};
    uint64_t revision{}, owner{};
    std::string failure{};

    bool matches(const ClosedTab &other) const {
        return generation == other.generation && id == other.id && revision == other.revision && owner == other.owner;
    }
};

struct ClosedTabHistory {
    static constexpr size_t capacity = 32;
    static constexpr size_t limit = 22 + capacity * (8 + 24 + 1 + 256 + 16 + 256);
    uint64_t generation{1}, last_id{};
    bool enabled{true};
    std::vector<ClosedTab> entries; // oldest first

    // SZH1: enabled, generation and high-water mark (LE64), count, then
    // ID, directory identity, strip position and absolute NUL-terminated path.
    std::string encode() const {
        // SZH2 adds a claim revision from the same high-water sequence,
        // the restoring PID and a bounded diagnostic after each path.
        std::string bytes = "SZH2";
        auto put = [&](uint64_t value) {
            for (unsigned shift = 0; shift < 64; shift += 8) bytes.push_back(char(value >> shift));
        };
        bytes.push_back(enabled);
        put(generation);
        put(last_id);
        bytes.push_back(char(entries.size()));
        for (const auto &entry : entries) {
            put(entry.id);
            put(entry.identity.filesystem);
            put(entry.identity.inode);
            put(entry.identity.generation);
            bytes.push_back(char(entry.position));
            bytes += entry.path;
            bytes.push_back('\0');
            put(entry.revision);
            put(entry.owner);
            bytes += entry.failure;
            bytes.push_back('\0');
        }
        return bytes;
    }

    bool decode(const std::string &bytes) {
        bool legacy = !bytes.compare(0, 4, "SZH1");
        if (bytes.size() < 22 || bytes.size() > limit || (!legacy && bytes.compare(0, 4, "SZH2"))) return false;
        size_t pos = 4;
        auto byte = [&] { return static_cast<unsigned char>(bytes[pos++]); };
        auto get = [&] {
            uint64_t value = 0;
            for (unsigned shift = 0; shift < 64; shift += 8) value |= uint64_t(byte()) << shift;
            return value;
        };
        auto flag = byte();
        generation = get();
        last_id = get();
        size_t count = byte();
        if (!generation || flag > 1 || (!flag && count) || count > capacity) return false;
        enabled = flag;
        entries.clear();
        while (entries.size() < count) {
            if (bytes.size() - pos < 35) return false;
            ClosedTab entry;
            entry.generation = generation;
            entry.id = get();
            entry.identity = {get(), get(), get(), 0};
            entry.position = byte();
            auto end = bytes.find('\0', pos);
            if (!entry.id || entry.id > last_id || (!entries.empty() && entries.back().id >= entry.id) ||
                !entry.identity.filesystem || !entry.identity.generation || entry.position >= 128 ||
                bytes[pos] != '/' || end == std::string::npos || end - pos > 255) return false;
            entry.path = bytes.substr(pos, end - pos);
            pos = end + 1;
            if (!legacy) {
                if (bytes.size() - pos < 17) return false;
                entry.revision = get();
                entry.owner = get();
                end = bytes.find('\0', pos);
                if (end == std::string::npos || end - pos > 255 || entry.owner > INT32_MAX ||
                    entry.revision > last_id || (entry.revision && entry.revision <= entry.id) ||
                    (entry.owner && (!entry.revision || end != pos))) return false;
                entry.failure = bytes.substr(pos, end - pos);
                pos = end + 1;
            }
            entries.push_back(std::move(entry));
        }
        return pos == bytes.size();
    }
};

} // namespace SzponTerm
