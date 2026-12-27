#pragma once

#include "szpontedit_document.hpp"
#include "../szpontdesktop/include/DocumentLaunch.hpp"
#include <cerrno>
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

struct FileList {
    std::vector<SzpontUI::FilePicker::OpenFile> files;
    std::vector<SzpontUI::ListEntry> problems;

    const char *read_from(const std::string &source) {
        const bool input = source == "-";
        int fd = input ? STDIN_FILENO : open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
        if (fd < 0) return "Cannot open file list";
        std::vector<std::string> records;
        auto error = read_records(fd, input, records);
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
            auto &name = records[i];
            if (auto reason = verify(name, prefix))
                problems.push_back({"#" + std::to_string(i + 1) + " — " + reason, display_path(name), ":file"});
        }
        return nullptr;
    }

private:
    static const char *read_records(int fd, bool input, std::vector<std::string> &records) {
        struct stat st{};
        file_version_t before{}, after{};
        if (!input && (fstat(fd, &st) || !S_ISREG(st.st_mode) || fversion(fd, &before)))
            return "Expected a readable regular file list";
        std::string record;
        char block[4096];
        size_t bytes = 0;
        for (;;) {
            ssize_t n = read(fd, block, sizeof(block));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return "Cannot read file list";
            if (!n) break;
            bytes += n;
            for (ssize_t i = 0; i < n; ++i) {
                if (records.size() == session_limit) return "File list exceeds the tab limit";
                if (!block[i]) {
                    if (record.empty()) return "Empty file name in file list";
                    records.push_back(std::move(record));
                    record.clear();
                } else {
                    if (record.size() == PATH_MAX - 1) return "File list record too long";
                    record += block[i];
                }
            }
        }
        if (!input && (st.st_size != static_cast<off_t>(bytes) || fversion(fd, &after) ||
            !SzpontDesktop::DocumentLaunch::same_object(before, after) || before.changes != after.changes))
            return "File list changed while reading";
        if (!record.empty()) return "Missing final NUL in file list";
        return records.empty() ? "Empty file list" : nullptr;
    }

    const char *verify(const std::string &name, const std::string &prefix) {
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
        for (const auto &file : files)
            if (file.path == doc.path || SzpontDesktop::DocumentLaunch::same_object(file.version, doc.version))
                return "Duplicate document";
        files.push_back({std::move(doc.path), doc.version, doc.parent});
        return nullptr;
    }
};

} // namespace SzpontEdit
