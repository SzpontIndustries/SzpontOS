#pragma once

#include <cerrno>
#include <charconv>
#include <cstdio>
#include <string>
#include <string_view>
#include <strings.h>
#include <vector>

namespace SzpontDesktop::DocumentLaunch {

inline constexpr char opener[] = "/usr/bin/xdg-open";
inline constexpr char document_separator[] = "--";
inline constexpr char containing_folder[] = "--containing-folder";
inline constexpr char file_manager[] = "/usr/bin/szponter";
inline constexpr char directory[] = "--szpont-open-directory";
inline constexpr char directory_location[] = "--szpont-directory-location";
inline constexpr char reveal_selection[] = "--szpont-reveal-selection-v1";
inline constexpr int stale_result = 9;
inline constexpr int partial_stale_result = 10;

enum class Manifest { Unknown, Files, Positions };

inline Manifest manifest(const std::string &path) {
    auto dot = path.rfind('.');
    if (dot == path.npos) return Manifest::Unknown;
    if (!strcasecmp(path.c_str() + dot, ".files0")) return Manifest::Files;
    if (!strcasecmp(path.c_str() + dot, ".positions0")) return Manifest::Positions;
    return Manifest::Unknown;
}

inline bool same_object(const file_version_t &a, const file_version_t &b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

// An empty first path is invalid in positions0. SZPOS1 adds a fourth NUL
// field to every triple: optional encoding ':' and four mandatory hex words.
inline constexpr std::string_view position_header{"\0SZPOS1\0", 8};
inline bool position_encoding(std::string_view name) {
    return name == "Windows-1250" || name == "ISO-8859-2" || name == "UTF-8" ||
           name == "UTF-16LE" || name == "UTF-16BE";
}

inline bool position_metadata(std::string_view field, std::string_view &encoding, file_version_t &expected) {
    const auto colon = field.find(':');
    if (colon == field.npos || field.size() != colon + 65) return false;
    auto name = field.substr(0, colon);
    if (!name.empty() && !position_encoding(name)) return false;
    auto digits = field.data() + colon + 1;
    file_version_t version{};
    for (auto word : {&version.filesystem, &version.inode, &version.generation, &version.changes}) {
        auto result = std::from_chars(digits, digits + 16, *word, 16);
        if (result.ec != std::errc{} || result.ptr != digits + 16) return false;
        digits += 16;
    }
    if (!version.filesystem) return false;
    encoding = name;
    expected = version;
    return true;
}

struct File {
    std::string path;
    file_version_t version{}, parent{};
    size_t line{}, column{};
    std::string encoding{};
    bool versioned_position{};

    bool needs_position_metadata() const { return versioned_position || !encoding.empty(); }
};

// One private argv element, never inherited by child processes. Each LP64
// token occupies four fixed-width hex words. Leave room for the NUL in
// ELF_STRING_BYTES. The resulting limit also fits ELF_MAX_ARGS with the
// executable, envelope and separator (or optional text position).
inline constexpr std::string_view option = "--szpont-documents";
inline constexpr std::string_view prefix = "--szpont-documents=1:";
inline constexpr size_t record_size = 8 * 16;
inline constexpr size_t limit = (4095 - prefix.size() - 16) / record_size;
static_assert(limit + 4 <= 128); // ELF_MAX_ARGS

inline void append_word(std::string &out, unsigned long value) {
    for (int shift = 60; shift >= 0; shift -= 4)
        out += "0123456789abcdef"[(value >> shift) & 15];
}

// Detect mismatched batches, reordered paths and damaged records. Include
// argv[0], position and separators, with NUL boundaries as in execve.
inline unsigned long checksum(unsigned long hash, std::string_view field) {
    for (unsigned char byte : field) hash = (hash ^ byte) * 1099511628211UL;
    return hash * 1099511628211UL;
}

inline bool attach(std::vector<std::string> &args, const std::vector<File> &files) {
    if (files.size() > limit) { errno = E2BIG; return false; }
    if (files.empty() || args.size() <= files.size()) { errno = EINVAL; return false; }
    std::string data(prefix);
    size_t index = args.size() - files.size();
    for (const auto &file : files) {
        if (file.path.empty() || file.path.front() != '/' || file.path.find('\0') != file.path.npos ||
            file.path != args[index++] ||
            !file.version.filesystem || !file.parent.filesystem) { errno = EINVAL; return false; }
        for (auto token : {file.version, file.parent}) {
            append_word(data, token.filesystem);
            append_word(data, token.inode);
            append_word(data, token.generation);
            append_word(data, token.changes);
        }
    }
    auto hash = checksum(14695981039346656037UL, data);
    for (const auto &arg : args) hash = checksum(hash, arg);
    append_word(data, hash);
    args.insert(args.begin() + 1, std::move(data));
    return true;
}

inline bool opener_arguments(const std::vector<File> &files, bool open_parent, std::vector<std::string> &args) {
    if (open_parent && files.size() != 1) { errno = EINVAL; return false; }
    args = {opener};
    if (!open_parent && files.size() == 1 && files.front().line) {
        const auto &file = files.front();
        if (!file.column) { errno = EINVAL; return false; }
        args.push_back("+" + std::to_string(file.line) + ":" + std::to_string(file.column));
    }
    args.push_back(open_parent ? containing_folder : document_separator);
    for (const auto &file : files) args.push_back(file.path);
    return attach(args, files);
}

inline bool present(int argc, char **argv) {
    return argc > 1 && std::string_view(argv[1]).substr(0, option.size()) == option;
}

// Decode directly into the receiver's ordered FilePicker::OpenFile list.
template<class Selection>
bool decode(int argc, char **argv, int first, std::string_view executable, Selection &selection) {
    if (first < 2 || first >= argc || executable != argv[0]) return false;
    size_t count = argc - first;
    std::string_view data(argv[1]);
    if (count > limit || data.size() != prefix.size() + count * record_size + 16 ||
        data.substr(0, prefix.size()) != prefix) return false;
    auto hash = checksum(14695981039346656037UL, data.substr(0, data.size() - 16));
    for (int i = 0; i < argc; ++i) if (i != 1) hash = checksum(hash, argv[i]);
    data.remove_prefix(prefix.size());
    auto word = [&](unsigned long &value) {
        value = 0;
        for (char c : data.substr(0, 16)) {
            auto digit = std::string_view("0123456789abcdef").find(c);
            if (digit == std::string_view::npos) return false;
            value = value * 16 + digit;
        }
        data.remove_prefix(16);
        return true;
    };
    Selection files;
    for (int i = first; i < argc; ++i) {
        if (argv[i][0] != '/') return false;
        files.push_back({argv[i], {}, {}});
        for (auto token : {&files.back().version, &files.back().parent}) {
            if (!word(token->filesystem) || !token->filesystem || !word(token->inode) ||
                !word(token->generation) || !word(token->changes)) return false;
        }
    }
    unsigned long expected;
    if (!word(expected) || expected != hash) return false;
    selection = std::move(files);
    return true;
}

// Search launches carry the original hit. A selection launch carries the
// directory itself and binds the inherited manifest descriptor and checksum
// to that directory in the same argv envelope.
struct DirectoryRequest {
    File hit;
    std::string parent_path;
    bool open_parent{};
    std::string selection_fd, selection_checksum;

    static bool requested(int argc, char **argv) {
        // A missing or damaged envelope must not turn its path into a CLI operand.
        if (present(argc, argv)) return true;
        for (int i = 1; i < argc; ++i) {
            std::string_view arg(argv[i]);
            if (arg == directory || arg == directory_location || arg == reveal_selection) return true;
        }
        return false;
    }

    bool parse(int argc, char **argv) {
        if (argc != 4 && argc != 6) return false;
        std::string_view mode(argv[2]);
        bool reveal = mode == reveal_selection;
        if (reveal ? argc != 6 : (argc != 4 || (mode != directory && mode != directory_location))) return false;
        std::vector<File> files;
        if (!decode(argc, argv, argc - 1, file_manager, files)) return false;
        auto &path = files.front().path;
        if (path.back() == '/' && !(reveal && path == "/")) return false;
        if (reveal && (!*argv[3] || std::string_view(argv[4]).size() != 16)) return false;
        selection_fd = reveal ? argv[3] : "";
        selection_checksum = reveal ? argv[4] : "";
        auto slash = path.rfind('/');
        parent_path = path.substr(0, slash ? slash : 1);
        hit = std::move(files.front());
        open_parent = mode == directory_location;
        return true;
    }
};

} // namespace SzpontDesktop::DocumentLaunch
