#pragma once

#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include "../../../szpontdesktop/include/DocumentLaunch.hpp"
#include "DiagnosticEncoding.hpp"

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

// Resolve paths from selection text, never from the launcher's process cwd.
inline const char *selection_path(std::string_view name, const std::string &base, std::string &path, bool &relative) {
    path.clear();
    relative = false;
    if (name.empty()) return "Missing document path";
    if (name.size() >= 6 && !strncasecmp(name.data(), "file:/", 6)) {
        if (!decode_uri(name, path)) return "Invalid or non-local file URI";
    } else if (name.front() == '/') path = name;
    else {
        if (name.find("://") != name.npos) return "Only local documents can be opened";
        relative = true;
        if (base.empty()) return "Session directory unavailable";
        path = base;
        if (path.back() != '/') path += '/';
        path += name;
    }
    if (path.size() >= PATH_MAX || path.compare(0, 2, "//") == 0 || !printable(path)) return "Invalid document path";
    return nullptr;
}

inline std::string_view unquote(std::string_view name) {
    if (name.size() >= 2 && (name.front() == '"' || name.front() == '\'') && name.front() == name.back())
        return name.substr(1, name.size() - 2);
    return name;
}

inline const char *selection_record(std::string_view text, const std::string &base, Launch::File &file, bool &relative) {
    auto literal = [&](std::string_view name) -> const char * {
        if (auto reason = selection_path(name, base, file.path, relative)) return reason;
        struct stat st{};
        if (!lstat(file.path.c_str(), &st)) return nullptr;
        return errno == ENOENT || errno == ENOTDIR ? "Document unavailable" : "Document path inaccessible";
    };
    if (printable(text) && !literal(text)) return nullptr;
    text.remove_prefix(text.find_first_not_of(" \t")); // Caller discards blank records.
    text = text.substr(0, text.find_last_not_of(" \t") + 1);
    auto reason = literal(text);
    if (!reason || !literal(unquote(text))) return nullptr;
    for (std::string_view prefix : {"In file included from ", "from ", "--> "}) {
        if (text.substr(0, prefix.size()) == prefix) {
            text.remove_prefix(prefix.size());
            break;
        }
    }

    // Match path:line[:column], optionally followed by a compiler message.
    // Keep colons inside names and check the longest literal operand first.
    auto digits = [&](size_t start) { return std::min(text.size(), text.find_first_not_of("0123456789", start)); };
    auto number = [&](size_t first, size_t last, size_t &value) {
        const char *end = text.data() + last;
        auto parsed = std::from_chars(text.data() + first, end, value);
        return parsed.ec == std::errc{} && parsed.ptr == end && value && value <= LONG_MAX;
    };
    for (size_t colon = text.find(':'); colon < 3 * PATH_MAX && colon < text.size(); colon = text.find(':', colon + 1)) {
        auto end_line = digits(colon + 1);
        if (end_line == colon + 1) continue;
        auto end = end_line;
        if (end < text.size() && text[end] == ':') {
            auto next = digits(end + 1);
            if (next > end + 1) end = next;
        }
        if (end < text.size() && std::string_view(":, \t").find(text[end]) == text.npos) continue;
        if (!literal(text.substr(0, end))) return nullptr;
        size_t line{}, column{};
        if (end != end_line && !literal(text.substr(0, end_line))) {
            if (!number(end_line + 1, end, file.line)) return "Invalid line number";
            return nullptr;
        }
        if (auto failure = literal(unquote(text.substr(0, colon)))) {
            reason = failure;
            colon = end - 1;
            continue;
        }
        if (!number(colon + 1, end_line, line)) return "Invalid line number";
        if (end != end_line && !number(end_line + 1, end, column)) return "Invalid column number";
        file.line = line;
        file.column = column;
        return nullptr;
    }
    return reason;
}

struct Diagnostic {
    size_t row{};
    Launch::File source;
    std::string canonical, directory;
    const char *skip{};

    // Hard links and repeated hits share decoding work, never positions.
    using Encodings = std::map<std::tuple<unsigned long, unsigned long, unsigned long, unsigned long>, DiagnosticEncoding>;

    auto key() const {
        const auto &v = source.version;
        return std::make_tuple(v.filesystem, v.inode, v.generation, v.changes);
    }

    const char *read_document(DiagnosticEncoding &result, const std::atomic<bool> &cancelled) const {
        const auto &v = source.version;
        int fd = open(canonical.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY);
        if (fd < 0) return "Document unavailable";
        struct Guard { int fd; ~Guard() { close(fd); } } guard{fd};
        auto pinned = [&] {
            file_version_t actual{};
            return !fversion(fd, &actual) && Launch::same_object(actual, v) && actual.changes == v.changes;
        };
        struct stat st{};
        if (!pinned() || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0)
            return "Document changed or not a readable file";
        if (size_t(st.st_size) > SzpontUI::max_text_bytes) return "File too large";
        std::string bytes(size_t(st.st_size), '\0');
        for (size_t pos = 0; pos < bytes.size();) {
            if (cancelled) return "Cancelled";
            auto n = read(fd, bytes.data() + pos, std::min<size_t>(65536, bytes.size() - pos));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return "Document unavailable";
            pos += n;
        }
        if (!pinned()) return "Document or folder changed";
        return result.decode(bytes, cancelled);
    }

    const char *check(Encodings &cache, const std::atomic<bool> &cancelled) const {
        auto &result = cache[key()];
        if (!result.name && !result.error) result.error = read_document(result, cancelled);
        if (result.error) return result.error;
        if (!Launch::position_encoding(result.name) || (!source.encoding.empty() && source.encoding != result.name))
            return "Document encoding changed";
        auto limit = result.columns.at(source.line);
        if (!limit) return "Invalid line number";
        if (!source.column || source.column > limit) return "Invalid column number";
        return nullptr;
    }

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

    void inspect(Encodings &cache) {
        if (!source.line || !source.column || source.line > LONG_MAX || source.column > LONG_MAX) {
            skip = "No valid line and column";
            return;
        }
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
        else cache[key()].columns.emplace(source.line, 0);
    }
};

struct Diagnostics {
    enum class Format { Verified, Automatic, Portable };
    static constexpr size_t max_bytes = 512 * 1024, max_records = 4096;
    std::vector<Diagnostic> items;
    std::string base;
    file_version_t version{};
    size_t eligible{};
    std::shared_ptr<const std::string> approved, automatic, portable;

    std::shared_ptr<const std::string> report(Format format) const {
        return format == Format::Portable ? portable : format == Format::Automatic ? automatic : approved;
    }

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

    bool revalidate(const std::atomic<bool> &cancelled) const {
        if (!eligible || !base_current()) return false;
        Diagnostic::Encodings cache;
        for (const auto &item : items)
            if (!item.skip) cache[item.key()].columns.emplace(item.source.line, 0);
        for (const auto &item : items) {
            if (item.skip) continue;
            if (cancelled || !item.current() || item.source.encoding.empty() || item.check(cache, cancelled)) return false;
        }
        return current();
    }

    // The private checkpoint also pins aliases and the chosen base. Neither
    // is recoverable from canonical report paths, especially in portable mode.
    std::string checkpoint() const {
        std::string bytes;
        auto token = [&](const file_version_t &v) {
            bytes.append(reinterpret_cast<const char *>(&v), sizeof(v));
        };
        bytes.append(base).push_back('\0');
        token(version);
        std::set<std::string_view> seen;
        for (const auto &item : items) {
            if (item.skip || !seen.insert(item.source.path).second) continue;
            bytes.append(item.source.path).push_back('\0');
            bytes.append(item.canonical).push_back('\0');
            token(item.source.version);
            token(item.source.parent);
        }
        return bytes;
    }

    // Only for checking an already staged inode, never for generating a report.
    bool restore_checkpoint(std::string_view bytes) {
        auto path = [&](std::string &out) {
            auto n = bytes.find('\0');
            if (n >= PATH_MAX || (n && bytes.front() != '/')) return false;
            out = bytes.substr(0, n);
            bytes.remove_prefix(n + 1);
            return true;
        };
        auto token = [&](file_version_t &v) {
            if (bytes.size() < sizeof(v)) return false;
            std::memcpy(&v, bytes.data(), sizeof(v));
            bytes.remove_prefix(sizeof(v));
            return true;
        };
        if (!path(base) || !token(version)) return false;
        while (!bytes.empty()) {
            if (items.size() == max_records) return false;
            auto &item = items.emplace_back();
            if (!path(item.source.path) || item.source.path.empty() || !path(item.canonical) || item.canonical.empty() ||
                !token(item.source.version) || !token(item.source.parent)) return false;
            item.directory = item.canonical.substr(0, std::max<size_t>(1, item.canonical.rfind('/')));
        }
        return !items.empty();
    }

    // Never truncate or downgrade a report to fit. The editor and verified
    // export share the same bytes; each other format has its own byte budget.
    std::shared_ptr<const std::string> serialize(Format format) const {
        std::string stream;
        if (format != Format::Portable) stream.assign(Launch::position_header);
        for (const auto &item : items) {
            if (item.skip) continue;
            const auto &file = item.source;
            stream.append(item.canonical).push_back('\0');
            stream.append(std::to_string(file.line)).push_back('\0');
            stream.append(std::to_string(file.column)).push_back('\0');
            if (format != Format::Portable) {
                if (format == Format::Verified) stream.append(file.encoding);
                stream.push_back(':');
                const auto &v = file.version;
                for (auto word : {v.filesystem, v.inode, v.generation, v.changes}) Launch::append_word(stream, word);
                stream.push_back('\0');
            }
            if (stream.size() > max_bytes) return {};
        }
        return std::make_shared<const std::string>(std::move(stream));
    }

    const char *review(const std::atomic<bool> &cancelled) {
        if (!base_current()) return "Base folder changed; choose it again";
        Diagnostic::Encodings cache;
        for (auto &item : items) {
            if (cancelled) return "Cancelled";
            item.inspect(cache);
        }
        size_t documents = 0;
        for (auto &item : items) {
            if (cancelled) return "Cancelled";
            if (item.skip) continue;
            item.skip = item.check(cache, cancelled);
            if (item.skip) continue;
            auto &result = cache.at(item.key());
            item.source.encoding = result.name;
            if (!result.approved) {
                result.approved = true;
                ++documents;
            }
            if (++eligible > max_records || documents > 512)
                return "Select fewer positions (512 tabs / 4096 records / 512 KiB)";
        }
        if (eligible) {
            portable = serialize(Format::Portable);
            if (!portable) return "Select fewer positions (max 4096 records / 512 KiB)";
            automatic = serialize(Format::Automatic);
            approved = serialize(Format::Verified);
        }
        if (cancelled) return "Cancelled";
        if (!current()) return "Source changed; press R to review again";
        return nullptr;
    }

    // Each launch needs a fresh descriptor at offset zero.
    const char *stage(int &input) const {
        if (!approved) return "No available diagnostics";
        const auto &stream = *approved;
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
