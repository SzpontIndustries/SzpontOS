#pragma once

#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cstdlib>
#include <fcntl.h>
#include <set>
#include <string>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include "../../../szpontdesktop/include/DocumentLaunch.hpp"

namespace SzpontTerminal::DocumentOpen {

inline bool printable(std::string_view text) {
    if (!SzpontUI::Utf8::valid(text)) return false;
    for (size_t i = 0; i < text.size();) {
        auto cp = SzpontUI::StringUtils::decode_utf8(text, i);
        if (cp < 32 || (cp >= 127 && cp <= 159) || (cp >= 0x2028 && cp <= 0x202e) ||
            (cp >= 0x2066 && cp <= 0x2069) || cp == 0x200e || cp == 0x200f || cp == 0x061c) return false;
    }
    return true;
}

// Only URI operands are percent-decoded. Pass an absolute filename to the
// opener so neither a literal '%' nor a leading option is interpreted again.
inline bool decode_uri(std::string_view uri, std::string &path) {
    uri.remove_prefix(5);
    if (uri.substr(0, 2) == "//") {
        uri.remove_prefix(2);
        auto slash = uri.find('/');
        if (slash != 0 && (slash != 9 || strncasecmp(uri.data(), "localhost", 9))) return false;
        uri.remove_prefix(slash);
    }
    if (uri.empty() || uri.front() != '/' || uri.find_first_of("?#") != uri.npos) return false;
    for (size_t i = 0; i < uri.size(); ++i) {
        if (uri[i] != '%') {
            path += uri[i];
            continue;
        }
        if (i + 2 >= uri.size()) return false;
        unsigned byte{};
        auto end = uri.data() + i + 3;
        auto result = std::from_chars(end - 2, end, byte, 16);
        if (result.ec != std::errc{} || result.ptr != end || byte == '/') return false;
        path += static_cast<char>(byte);
        i += 2;
    }
    return true;
}

inline bool position(std::string &path, size_t &line, size_t &column) {
    auto pop = [&](size_t &number) {
        auto colon = path.rfind(':');
        if (colon == path.npos || colon <= path.rfind('/') + 1) return false;
        auto end = path.data() + path.size();
        auto result = std::from_chars(path.data() + colon + 1, end, number);
        if (result.ec != std::errc{} || result.ptr != end || !number || number > LONG_MAX) return false;
        path.resize(colon);
        return true;
    };
    if (!pop(line)) return false;
    auto colon = path.rfind(':');
    if (colon != path.npos && path.find_first_not_of("0123456789", colon + 1) == path.npos) {
        column = line;
        return pop(line);
    }
    return true;
}

inline const char *prepare(std::string_view text, const std::string &cwd, bool folder,
                           SzpontDesktop::DocumentLaunch::File &file, std::vector<std::string> &args) {
    auto &path = file.path;
    if (text.size() >= 6 && !strncasecmp(text.data(), "file:/", 6)) {
        if (!decode_uri(text, path)) return "Invalid or non-local file URI";
    } else {
        if (text.empty()) return "Select a document path first";
        if (text.front() != '/') {
            if (text.find("://") != text.npos) return "Only local documents can be opened";
            struct stat dir{};
            if (cwd.empty() || cwd.front() != '/' || stat(cwd.c_str(), &dir) || !S_ISDIR(dir.st_mode) ||
                access(cwd.c_str(), X_OK)) return "Session directory unavailable";
            path = cwd;
            if (path.back() != '/') path += '/';
        }
        path += text;
    }
    if (path.compare(0, 2, "//") == 0 || path.size() >= PATH_MAX || !printable(path)) return "Invalid document path";

    // A literal entry (even a dangling symlink) wins over a diagnostic.
    struct stat st{};
    if (lstat(path.c_str(), &st) && (errno != ENOENT || !position(path, file.line, file.column)))
        return "Document unavailable";
    if (stat(path.c_str(), &st) || !S_ISREG(st.st_mode) || access(path.c_str(), R_OK))
        return "Not a readable regular file";

    args = {SzpontDesktop::DocumentLaunch::opener};
    if (folder) args.push_back("--show-in-folder");
    else if (file.line) {
        args.insert(args.end(), {"--line", std::to_string(file.line)});
        if (file.column) args.insert(args.end(), {"--column", std::to_string(file.column)});
    }
    args.insert(args.end(), {"--", path});
    return nullptr;
}

namespace Launch = SzpontDesktop::DocumentLaunch;

inline void append_position(std::string &stream, const std::string &path, size_t line, size_t column) {
    stream.append(path).append(1, '\0').append(std::to_string(line)).append(1, '\0')
          .append(std::to_string(column)).append(1, '\0');
}

struct Diagnostic {
    size_t row{};
    Launch::File source;
    std::string canonical, directory;
    const char *skip{};

    // Also used in the forked child: no allocations or UI state here.
    bool current() const {
        char resolved[PATH_MAX];
        struct stat st{};
        file_version_t file{}, parent{};
        return realpath(source.path.c_str(), resolved) && canonical == resolved &&
               !lstat(resolved, &st) && S_ISREG(st.st_mode) && !access(resolved, R_OK) &&
               !szpont_lversion(directory.c_str(), &parent) && Launch::same_object(source.parent, parent) &&
               !szpont_lversion(resolved, &file) && Launch::same_object(source.version, file) &&
               source.version.changes == file.changes;
    }

    void inspect() {
        char resolved[PATH_MAX];
        if (!realpath(source.path.c_str(), resolved) || !printable(resolved)) {
            skip = "Document unavailable";
            return;
        }
        canonical = resolved;
        directory = canonical.substr(0, canonical.rfind('/'));
        if (directory.empty()) directory = "/";
        if (!source.version.filesystem && (szpont_lversion(resolved, &source.version) ||
            szpont_lversion(directory.c_str(), &source.parent))) {
            skip = "Document unavailable";
            return;
        }
        if (!current()) skip = "Document changed or not a readable file";
    }
};

struct Diagnostics {
    std::vector<Diagnostic> items;
    std::string base;
    file_version_t version{};
    size_t eligible{};

    bool base_current() const {
        file_version_t now{};
        struct stat st{};
        return base.empty() || (!lstat(base.c_str(), &st) && S_ISDIR(st.st_mode) && !access(base.c_str(), X_OK) &&
               !szpont_lversion(base.c_str(), &now) && Launch::same_object(version, now));
    }

    bool current() const {
        if (!base_current()) return false;
        for (const auto &item : items) if (!item.skip && !item.current()) return false;
        return base_current();
    }

    // Build a fresh, immutable stdin for each attempt. A pipe could block
    // before the opener is running, and a retry must start at offset zero.
    const char *stage(int &input) const {
        std::set<std::tuple<unsigned long, unsigned long, unsigned long>> tabs;
        std::string stream;
        size_t count = 0;
        for (const auto &item : items) {
            if (item.skip) continue;
            const auto &file = item.source;
            const auto &v = file.version;
            tabs.emplace(v.filesystem, v.inode, v.generation);
            append_position(stream, item.canonical, file.line, file.column);
            if (++count > 4096 || stream.size() > 512 * 1024 || tabs.size() > 512)
                return "Select fewer positions (512 tabs / 4096 records / 512 KiB)";
        }
        if (!count) return "No available diagnostics";
        input = memfd_create("szponterm-positions", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (input == STDIN_FILENO) {
            input = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
            close(STDIN_FILENO);
        }
        if (input < 0) return "Cannot create diagnostic input";
        for (size_t offset = 0; offset < stream.size();) {
            auto n = write(input, stream.data() + offset, stream.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return "Cannot write diagnostic input";
            offset += n;
        }
        if (fcntl(input, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) < 0 ||
            lseek(input, 0, SEEK_SET) < 0) return "Cannot finalize diagnostic input";
        return nullptr;
    }
};

} // namespace SzpontTerminal::DocumentOpen
