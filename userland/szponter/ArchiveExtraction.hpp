#pragma once
#include "FileOperations.hpp"
#include <SzpontUI/Core/Utf8.hpp>
#include <algorithm>
#include <cstring>

namespace Szponter::FileOperations {

struct ArchiveExtraction {
    struct Member {
        std::string path, link;
        size_t offset{}, size{}, modified{}, mode{};
        char type{'5'};
        bool selected{true};
        bool directory() const { return type == '5'; }
    };
    // A trailing separator in the key keeps each subtree contiguous, even
    // when a sibling's name starts with the same bytes (e.g. a, a.txt).
    std::map<std::string, Member> members;
    size_t length{}, available{};
    bool known{}, occupied{}, reviewed{};
    std::string temporary, published;
    std::shared_ptr<TransferPlan> stage;

    static bool octal(const char *field, size_t width, size_t &value) {
        size_t i = 0;
        while (i < width && field[i] == ' ') ++i;
        size_t first = i;
        value = 0;
        for (; i < width && field[i] >= '0' && field[i] <= '7'; ++i)
            value = value * 8 + field[i] - '0'; // At most twelve octal digits.
        if (i == first) return false;
        for (; i < width; ++i) if (field[i] && field[i] != ' ') return false;
        return true;
    }

    static bool text(const char *field, size_t width, std::string &value) {
        value.assign(field, strnlen(field, width));
        for (size_t i = value.size(); i < width; ++i) if (field[i]) return false;
        return SzpontUI::Utf8::valid(value) && std::none_of(value.begin(), value.end(),
            [](unsigned char c) { return c < 32 || c == 127; });
    }

    // Only member names and hard link names are rooted at the archive.
    static bool normalize(std::string &path, bool directory) {
        if (path.empty() || path.front() == '/' || (!directory && path.back() == '/')) return false;
        std::string out;
        for (size_t i = 0; i < path.size();) {
            auto end = path.find('/', i);
            auto part = path.substr(i, end - i);
            if (part.empty() || part == ".." || part.size() > 127) return false;
            if (part != ".") {
                if (!out.empty()) out += '/';
                out += part;
            } else if (end == path.npos && !directory) return false;
            if (end == path.npos) break;
            i = end + 1;
        }
        path = std::move(out);
        return (directory || !path.empty()) && path.size() < 255 && std::count(path.begin(), path.end(), '/') < 64;
    }

    bool header(const char *h, size_t offset, size_t &size) {
        size_t sum = 0, stored;
        for (size_t i = 0; i < 512; ++i) sum += (148 <= i && i < 156) ? 32 : (unsigned char)h[i];
        if (!octal(h + 148, 8, stored) || sum != stored || memcmp(h + 257, "ustar", 6) ||
            memcmp(h + 263, "00", 2)) return false;
        Member m;
        m.offset = offset;
        m.type = h[156] ? h[156] : '0';
        std::string prefix;
        if (!strchr("0125", m.type) || !octal(h + 100, 8, m.mode) || !octal(h + 136, 12, m.modified) ||
            !octal(h + 124, 12, size) || (m.type != '0' && size) || size > length - offset ||
            !text(h, 100, m.path) || m.path.empty() || m.path.front() == '/' || !text(h + 345, 155, prefix) ||
            !text(h + 157, 100, m.link) || (m.link.empty() != (m.type != '1' && m.type != '2'))) return false;
        m.size = size;
        if (!prefix.empty()) m.path = prefix + '/' + m.path;
        if (!normalize(m.path, m.directory()) || (m.type == '1' && !normalize(m.link, false)) ||
            (m.type == '2' && m.link.front() == '/')) return false;
        if (m.path.empty()) return true; // A tar of '.' may include its own root.
        for (size_t i = m.path.find('/'); i != m.path.npos; i = m.path.find('/', i + 1)) {
            auto &parent = members[m.path.substr(0, i + 1)];
            if (!parent.directory()) return false;
            parent.path = m.path.substr(0, i);
        }
        auto &slot = members[m.path + '/'];
        if (slot.offset || (!slot.path.empty() && !m.directory()) || members.size() > 16384) return false;
        slot = std::move(m);
        return true;
    }

    // Resolve against the virtual tree, never the host. Expand links before
    // interpreting '..', including links used as intermediate components.
    bool safe_link(const Member &m, bool selected) const {
        if (m.type == '1') {
            auto it = members.find(m.link + '/');
            return it != members.end() && it->second.type == '0' && (!selected || it->second.selected);
        }
        if (m.type != '2') return true;
        auto base = m.path.substr(0, m.path.rfind('/') + 1);
        auto rest = m.link;
        unsigned hops = 1;
        while (!rest.empty()) {
            auto end = rest.find('/');
            auto part = rest.substr(0, end);
            rest.erase(0, end == rest.npos ? rest.size() : end + 1);
            if (part.empty() || part == ".") continue;
            if (part == "..") {
                if (base.empty()) return false;
                base.pop_back();
                base.resize(base.rfind('/') + 1);
                continue;
            }
            auto it = members.find(base + part + '/');
            if (it == members.end() || (selected && !it->second.selected)) return false;
            const auto &target = it->second;
            if (target.type == '2') {
                if (++hops > 16) return false;
                rest = target.link + (end == rest.npos ? "" : "/" + rest);
            } else if (target.directory()) base = it->first;
            else return end == rest.npos;
        }
        return true;
    }

    void toggle(size_t row) {
        if (row >= members.size()) return;
        auto it = members.begin();
        std::advance(it, row);
        const auto &key = it->first;
        bool select = !it->second.selected;
        for (; it != members.end() && !it->first.compare(0, key.size(), key); ++it) it->second.selected = select;
        if (select) for (size_t i = key.find('/'); i < key.size(); i = key.find('/', i + 1))
            members.at(key.substr(0, i + 1)).selected = true;
    }
};

} // namespace Szponter::FileOperations
