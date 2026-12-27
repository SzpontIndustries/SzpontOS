#pragma once

#include "szpontedit_document.hpp"
#include "../szpontdesktop/include/DocumentLaunch.hpp"
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontEdit {

inline std::string display_path(std::string_view path) {
    std::string label;
    for (unsigned char c : path) {
        if (c == '\\') label += "\\\\";
        else if (c == '\n') label += "\\n";
        else if (c == '\r') label += "\\r";
        else if (c == '\t') label += "\\t";
        else if (c < 32 || c == 127) {
            label += "\\x";
            label += "0123456789abcdef"[c >> 4];
            label += "0123456789abcdef"[c & 15];
        } else label += c;
    }
    return label;
}

struct Position {
    size_t line{}, column{1}; // One-based; zero line means no startup request.
};

struct FileList {
    struct Record {
        std::string path;
        Position position;
    };
    std::vector<SzpontUI::FilePicker::OpenFile> files;
    // Only populated for positional lists, in the same order as files.
    std::vector<std::vector<Position>> positions;
    std::vector<SzpontUI::ListEntry> problems;

    const char *read_from(const std::string &source, bool positioned = false) {
        const bool input = source == "-";
        int fd = input ? STDIN_FILENO : open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
        if (fd < 0) return "Cannot open file list";
        std::vector<Record> records;
        auto error = read_records(fd, input, positioned, records);
        if (!input && close(fd) && !error) error = "Cannot close file list";
        if (error) return error;

        // Finish framing the entire stream before inspecting any document.
        char cwd[PATH_MAX];
        std::string prefix;
        if (getcwd(cwd, sizeof(cwd))) {
            prefix = cwd;
            if (prefix.back() != '/') prefix += '/';
        }
        for (size_t i = 0; i < records.size(); ++i) {
            const auto &[name, location] = records[i];
            if (auto reason = verify(name, prefix, location))
                problems.push_back({"#" + std::to_string(i + 1) + " — " + reason, display_path(name), ":file"});
            if (files.size() > session_limit) return "File list exceeds the tab limit";
        }
        return nullptr;
    }

private:
    static bool coordinate(const std::string &field, size_t &value) {
        const auto end = field.data() + field.size();
        const auto result = std::from_chars(field.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end && value && value <= LONG_MAX;
    }

    static const char *read_records(int fd, bool input, bool positioned, std::vector<Record> &records) {
        struct stat st{};
        file_version_t before{}, after{};
        if (!input && (fstat(fd, &st) || !S_ISREG(st.st_mode) || fversion(fd, &before)))
            return "Expected a readable regular file list";
        Record record;
        std::string field;
        char block[4096];
        size_t bytes = 0;
        for (;;) {
            ssize_t n = read(fd, block, sizeof(block));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return "Cannot read file list";
            if (!n) break;
            bytes += n;
            if (positioned && bytes > 512 * 1024) return "Position list exceeds 512 KiB";
            for (ssize_t i = 0; i < n; ++i) {
                if (records.size() == (positioned ? 4096 : session_limit))
                    return positioned ? "Position list exceeds 4096 records" : "File list exceeds the tab limit";
                if (block[i]) {
                    if (record.path.empty() && field.size() == PATH_MAX - 1) return "File list record too long";
                    field += block[i];
                    continue;
                }
                if (record.path.empty()) {
                    if (field.empty()) return "Empty file name in file list";
                    record.path.swap(field);
                    if (positioned) continue;
                } else if (!record.position.line) {
                    if (!coordinate(field, record.position.line)) return "Invalid or out-of-range line";
                    field.clear();
                    continue;
                } else if (!coordinate(field, record.position.column)) return "Invalid or out-of-range column";
                records.push_back(std::move(record));
                record = {};
                field.clear();
            }
        }
        if (!input && (st.st_size != static_cast<off_t>(bytes) || fversion(fd, &after) ||
            !SzpontDesktop::DocumentLaunch::same_object(before, after) || before.changes != after.changes))
            return "File list changed while reading";
        if (!field.empty() || !record.path.empty())
            return positioned ? "Incomplete PATH, LINE, COLUMN record" : "Missing final NUL in file list";
        return records.empty() ? "Empty file list" : nullptr;
    }

    const char *verify(const std::string &name, const std::string &prefix, Position location) {
        Document doc;
        if (name.front() != '/' && prefix.empty()) return "Current directory unavailable";
        doc.path = name.front() == '/' ? name : prefix + name;
        if (doc.path.size() >= PATH_MAX) return "Absolute path too long";
        auto slash = doc.path.rfind('/');
        auto parent = doc.path.substr(0, slash ? slash : 1);
        if (lstat(doc.path.c_str(), &doc.identity)) return "Missing or inaccessible document";
        if (!S_ISREG(doc.identity.st_mode)) return "Not a regular file";
        if (szpont_lversion(parent.c_str(), &doc.parent) || szpont_lversion(doc.path.c_str(), &doc.version) ||
            doc.inspect().change != DiskChange::Unchanged) return "Cannot verify file or folder";
        for (size_t i = 0; i < files.size(); ++i) {
            const auto &file = files[i];
            const bool same = SzpontDesktop::DocumentLaunch::same_object(file.version, doc.version);
            if (!same && file.path != doc.path) continue;
            if (!location.line) return "Duplicate document";
            if (!same || file.version.changes != doc.version.changes) return "Document changed while reading list";
            positions[i].push_back(location);
            return nullptr;
        }
        files.push_back({std::move(doc.path), doc.version, doc.parent});
        if (location.line) positions.push_back({location});
        return nullptr;
    }
};

} // namespace SzpontEdit
