#pragma once

#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <cerrno>
#include <charconv>
#include <climits>
#include <string>
#include <strings.h>
#include <sys/stat.h>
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

} // namespace SzpontTerminal::DocumentOpen
