#pragma once

#include "TerminalTabs.hpp"
#include <algorithm>
#include <fcntl.h>
#include <limits.h>
#include <string_view>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace SzponTerm {

struct DocumentSetImport {
    static constexpr size_t byte_limit = 512 * 1024, record_limit = 1024;
    struct Row {
        std::string source, path, position, error;
        file_version_t version{};
        bool selected{}, duplicate{};
        auto key() const { return std::make_tuple(version.filesystem, version.inode, version.generation); }
    };
    std::string list, title, failure;
    file_version_t version{};
    SessionDirectory base;
    std::vector<Row> rows;
    size_t cursor{}, opened{}, failed{};

    static bool coordinate(std::string_view field, long &value) {
        value = 0;
        for (unsigned char c : field) {
            if (c < '0' || c > '9' || value > (LONG_MAX - (c - '0')) / 10) return false;
            value = value * 10 + c - '0';
        }
        return value > 0;
    }

    static bool inspect(const std::string &path, file_version_t &token) {
        struct stat st{};
        if (lstat(path.c_str(), &st) || !S_ISREG(st.st_mode)) return false;
        int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
        if (fd < 0) return false;
        bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && !fversion(fd, &token) &&
                  token.filesystem && token.generation;
        close(fd);
        return ok;
    }

    std::string parse(std::string_view bytes, bool positions, bool rooted) {
        auto take = [&](std::string_view &field) {
            auto end = bytes.find('\0');
            if (end == bytes.npos) return false;
            field = bytes.substr(0, end);
            bytes.remove_prefix(end + 1);
            return true;
        };
        std::set<decltype(Row{}.key())> seen;
        while (!bytes.empty()) {
            if (rows.size() == record_limit) return "Document list exceeds 1024 records.";
            std::string_view name, line, column;
            if (!take(name) || (positions && (!take(line) || !take(column))))
                return "Incomplete NUL record #" + std::to_string(rows.size() + 1);
            auto &row = rows.emplace_back();
            if (name.empty() || name.size() >= PATH_MAX || !SzpontUI::Utf8::valid(std::string(name)) ||
                std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; })) {
                row.error = "Invalid path";
                continue;
            }
            row.source = name;
            if (positions) {
                long l, c;
                if (!coordinate(line, l) || !coordinate(column, c)) {
                    row.error = "Invalid line or column";
                    continue;
                }
                row.position = "+" + std::to_string(l) + "," + std::to_string(c);
            }
            if (rooted && (name.front() == '/' || ("/" + row.source + "/").find("/../") != std::string::npos)) {
                row.error = "Expected relative path beneath base";
                continue;
            }
            if (name.front() != '/') row.source = base.path + (base.path == "/" ? "" : "/") + row.source;
            char resolved[PATH_MAX];
            if (!realpath(row.source.c_str(), resolved)) {
                row.error = "Unavailable";
                continue;
            }
            row.path = resolved;
            if (rooted && base.path != "/" && row.path.find(base.path + "/") != 0)
                row.error = "Outside base directory";
            else if (!inspect(row.path, row.version)) row.error = "Not a readable file";
            else {
                row.duplicate = !seen.insert(row.key()).second;
                row.selected = !row.duplicate;
            }
        }
        return rows.empty() ? "Empty document list." : "";
    }
};

} // namespace SzponTerm
