#pragma once

#include "szpontedit_document.hpp"
#include "szpontedit_locale.hpp"
#include "../szpontdesktop/src/OpenCollectionRoot.hpp"
#include "../szpontdesktop/include/DocumentLaunch.hpp"
#include "../szpontdesktop/src/OpenCollectionReport.hpp"
#include "../szponter/DocumentSearch.hpp"
#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <limits.h>
#include <map>
#include <tuple>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop::Collection {
#include "../szpontdesktop/src/GrepMatchReport.hpp"
}

namespace SzpontEdit {

using MatchReport = SzpontDesktop::Collection::GrepMatchReport;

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
    std::optional<Encoding> encoding{};
    // Records contain views into report.bytes. Keep that object stationary
    // through list filtering, asynchronous opens and subsequent F4 visits.
    std::shared_ptr<const MatchReport> report{};
    size_t record{};
};

// TextArea and Buffer use normalized UTF-8. SZGREP1 start/end count Unicode
// scalars, while column counts graphemes and tab stops, not bytes.
inline size_t verified_match(const Position &p, std::string_view text) {
    const auto &rows = p.report->records;
    const auto &hit = rows[p.record];
    std::string before, after;
    for (size_t i = hit.before; i < hit.first; ++i) {
        before += rows[i].text;
        before += '\n';
    }
    for (size_t i = hit.last; i < hit.after; ++i) {
        after += '\n';
        after += rows[i].text;
    }
    size_t unique = text.npos;
    bool ambiguous = false;
    for (size_t line = 1, start = 0;; ++line) {
        auto end = text.find('\n', start);
        auto current = text.substr(start, end - start);
        const size_t tail = start + current.size() + after.size();
        if ((p.report->with_lines ? current == hit.text : line == p.line && !hit.match.empty()) &&
            start >= before.size() && (start == before.size() || text[start - before.size() - 1] == '\n') &&
            text.substr(start - before.size(), before.size()) == before &&
            (tail == text.size() || (tail < text.size() && text[tail] == '\n')) &&
            text.substr(start + current.size(), after.size()) == after) {
            auto check = hit;
            check.text = current;
            if (MatchReport::matches(check)) {
                size_t byte = 0;
                for (size_t i = 0; i < hit.start; ++i) SzpontUI::StringUtils::decode_utf8(current, byte);
                if (line == p.line) return start + byte;
                if (unique != text.npos) ambiguous = true;
                unique = start + byte;
            }
        }
        if (end == text.npos || (!p.report->with_lines && line >= p.line)) break;
        start = end + 1;
    }
    return ambiguous ? text.npos : unique;
}

struct FileList {
    struct Tree : SzpontDesktop::OpenCollectionRoot {
        std::map<std::string, file_version_t> scanned;
    };
    using Project = std::shared_ptr<Tree>;
    Project project;
    using File = SzpontUI::FilePicker::OpenFile;
    std::vector<File> folders;
    std::vector<std::string> manifest;
    std::string origin;
    bool matches{};
    size_t skipped{}, changed{}, unavailable{};

    std::string record_name(const std::string &path) const {
        if (!project || project->path().empty() || !project->contains(path)) return path;
        return path.substr(project->path().size() + (project->path() != "/"));
    }

    void issue(const char *reason, const std::string &path, int code) {
        bool stale = code == EAGAIN;
        bool skip = code == ELOOP || code == EINVAL || code == E2BIG;
        ++(stale ? changed : skip ? skipped : unavailable);
        problems.push_back({msg_id(stale ? "Changed" : skip ? "Skipped" : "Unavailable") +
            " · " + msg_id(reason), display_path(path), ":file"});
    }

    static bool current(const Project &root, const SzpontUI::FilePicker::OpenFile &file) {
        if (!root) return true;
        if (!root->scanned.empty()) {
            auto path = file.path;
            while (path.size() > 1) {
                auto slash = path.rfind('/');
                if (slash == path.npos) return false;
                path.resize(slash ? slash : 1);
                auto it = root->scanned.find(path);
                if (it == root->scanned.end()) continue;
                file_version_t now{};
                char resolved[PATH_MAX];
                if (!realpath(path.c_str(), resolved) || path != resolved || szpont_lversion(path.c_str(), &now) ||
                    !SzpontDesktop::DocumentLaunch::same_object(it->second, now) || now.changes != it->second.changes)
                    return false;
            }
        }
        if (root->path().empty()) return true;
        if (!root->contains(file.path)) return false;
        auto offset = root->path().size() + (root->path() != "/");
        return root->matches(file.path.substr(offset), file.path, file.parent, file.version);
    }

    struct Record {
        std::string path;
        Position position;
        file_version_t expected{};
    };
    std::vector<SzpontUI::FilePicker::OpenFile> files;
    // Only populated for positional lists, in the same order as files.
    std::vector<std::vector<Position>> positions;
    std::vector<SzpontUI::ListEntry> problems;

    const char *read_from(const std::string &source, bool positioned = false,
                          const file_version_t *picked = nullptr, const ExportProgress *progress = nullptr,
                          const std::string &base = {}, const file_version_t *directory = nullptr,
                          const std::vector<std::string> *replay = nullptr, bool report = false) {
        *this = {};
        // Pin before reading even a blocking stdin stream. Never fall back to cwd
        // when the directory selected in the picker has disappeared.
        if (report && !base.empty()) return "Match reports use absolute paths.";
        if (!base.empty()) {
            auto root = std::make_shared<Tree>();
            if (!root->prepare(base.c_str(), true) || (directory &&
                (!SzpontDesktop::DocumentLaunch::same_object(*directory, root->version()) ||
                 directory->changes != root->version().changes)))
                return "Choose an accessible, unchanged project folder without symlinks.";
            project = std::move(root);
        }
        std::vector<Record> records;
        if (replay) {
            for (auto &path : *replay) records.push_back({path, {}, {}});
        } else {
            const bool input = source == "-";
            int fd = input ? STDIN_FILENO : open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
            if (fd < 0) return "Cannot open file list";
            if (picked) {
                char magic[8];
                report = pread(fd, magic, sizeof(magic), 0) == sizeof(magic) &&
                         std::string_view(magic, sizeof(magic)) == std::string_view("SZGREP1\0", 8);
            }
            auto error = report ? read_matches(fd, input, records, picked) :
                                  read_records(fd, input, positioned, records, picked, progress);
            if (!input && close(fd) && !error) error = "Cannot close file list";
            if (error) return error;
        }
        if (report) {
            matches = positioned = true;
            project.reset(); // SZGREP1 paths are absolute, never rebased.
        }
        if (!positioned || report) origin = source;

        // Finish framing the entire stream before inspecting any document.
        char cwd[PATH_MAX];
        std::string prefix;
        if (!project && getcwd(cwd, sizeof(cwd))) {
            prefix = cwd;
            if (prefix.back() != '/') prefix += '/';
        }
        auto key = [](const file_version_t &v) { return std::make_tuple(v.filesystem, v.inode, v.generation); };
        std::map<decltype(key({})), std::optional<Encoding>> interpretations;
        for (const auto &r : records) if (r.position.encoding && !report) {
            auto [it, fresh] = interpretations.emplace(key(r.expected), r.position.encoding);
            if (!fresh && it->second != r.position.encoding) it->second.reset();
        }
        for (size_t i = 0; i < records.size(); ++i) {
            if (progress && progress->state == ExportProgress::Cancelled) return "Import cancelled";
            const auto &[name, location, expected] = records[i];
            if (!positioned) manifest.push_back(name);
            errno = 0;
            if (auto reason = location.encoding && !report && !interpretations.at(key(expected)) ?
                    "Conflicting encodings. Select one interpretation." : verify(name, prefix, location, expected)) {
                if (!positioned) issue(reason, project && project->valid_record(name) ? project->join(name) : name, errno);
                else problems.push_back({"#" + std::to_string(i + 1) + " — " + msg_id(reason),
                    display_path(project && project->valid_record(name) ? project->join(name) : name), ":file"});
            }
            if (files.size() > session_limit) return "File list exceeds the tab limit";
        }
        if (project && !project->current()) return "Project folder changed. Choose it again.";
        return nullptr;
    }

private:
    static Encoding encoding_for(std::string_view name) {
        return name == "Windows-1250" ? Encoding::Windows1250 :
            name == "ISO-8859-2" ? Encoding::Iso88592 : name == "UTF-16LE" ? Encoding::Utf16LE :
            name == "UTF-16BE" ? Encoding::Utf16BE : Encoding::Utf8;
    }

    static const char *read_matches(int fd, bool input, std::vector<Record> &records, const file_version_t *picked) {
        struct stat st{};
        file_version_t before{}, after{};
        if (!input && (fstat(fd, &st) || !S_ISREG(st.st_mode) || fversion(fd, &before)))
            return "Expected a readable regular file list";
        if (picked && (!SzpontDesktop::DocumentLaunch::same_object(*picked, before) || picked->changes != before.changes))
            return "File list changed. Choose it again.";
        auto report = std::make_shared<MatchReport>();
        if (!report->read_report(fd, 512 * 1024, 4096)) return "Invalid, incomplete or oversized SZGREP1 report";
        if (!input && (st.st_size != off_t(report->bytes.size()) || fversion(fd, &after) ||
            !SzpontDesktop::DocumentLaunch::same_object(before, after) || before.changes != after.changes))
            return "File list changed while reading";
        for (auto index : report->hits) {
            const auto &r = report->records[index];
            records.push_back({std::string(r.path), {r.position.line, r.position.column, encoding_for(r.encoding), report, index}});
        }
        return records.empty() ? "No matches in report" : nullptr;
    }

    static bool metadata(std::string_view field, Record &record) {
        auto split = field.find(':');
        if (split == field.npos || field.size() != split + 65) return false;
        auto name = field.substr(0, split);
        if (!SzpontDesktop::DocumentLaunch::position_encoding(name)) return false;
        record.position.encoding = encoding_for(name);
        field.remove_prefix(split + 1);
        auto &v = record.expected;
        for (auto word : {&v.filesystem, &v.inode, &v.generation, &v.changes}) {
            auto end = field.data() + 16;
            auto result = std::from_chars(field.data(), end, *word, 16);
            if (result.ec != std::errc{} || result.ptr != end) return false;
            field.remove_prefix(16);
        }
        return v.filesystem != 0;
    }

    static bool coordinate(const std::string &field, size_t &value) {
        const auto end = field.data() + field.size();
        const auto result = std::from_chars(field.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end && value && value <= LONG_MAX;
    }

    static const char *read_records(int fd, bool input, bool positioned, std::vector<Record> &records,
                                    const file_version_t *picked, const ExportProgress *progress) {
        struct stat st{};
        file_version_t before{}, after{};
        if (!input && (fstat(fd, &st) || !S_ISREG(st.st_mode) || fversion(fd, &before)))
            return "Expected a readable regular file list";
        if (picked && (!SzpontDesktop::DocumentLaunch::same_object(*picked, before) || picked->changes != before.changes))
            return "File list changed. Choose it again.";
        Record record;
        std::string field;
        char block[4096];
        size_t bytes = 0;
        size_t header = 0;
        bool metadata_due = false;
        constexpr auto magic = SzpontDesktop::DocumentLaunch::position_header;
        for (;;) {
            if (progress && progress->state == ExportProgress::Cancelled) return "Import cancelled";
            ssize_t n = read(fd, block, sizeof(block));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return "Cannot read file list";
            if (!n) break;
            bytes += n;
            if (positioned && bytes > 512 * 1024) return "Position list exceeds 512 KiB";
            for (ssize_t i = 0; i < n; ++i) {
                if (positioned && header < magic.size() && (header || (bytes == size_t(n) && !i && !block[i]))) {
                    if (block[i] != magic[header++]) return "Unknown position stream version";
                    continue;
                }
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
                } else if (metadata_due) {
                    if (!metadata(field, record)) return "Invalid position encoding or file version";
                    metadata_due = false;
                } else {
                    if (!coordinate(field, record.position.column)) return "Invalid or out-of-range column";
                    if (header) {
                        metadata_due = true;
                        field.clear();
                        continue;
                    }
                }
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

    const char *verify(const std::string &name, const std::string &prefix, Position location,
                       const file_version_t &expected) {
        Document doc;
        if (project) {
            if (!project->valid_record(name)) { errno = EINVAL; return "Expected a relative path inside the project"; }
            if (!project->snapshot(name, doc.path, doc.parent, doc.version))
                return errno == ELOOP ? "Symlinks are not allowed in project paths" : "Cannot verify file or folder";
        } else {
            if (name.front() != '/' && prefix.empty()) return "Current directory unavailable";
            doc.path = name.front() == '/' ? name : prefix + name;
            if (doc.path.size() >= PATH_MAX) return "Absolute path too long";
            auto slash = doc.path.rfind('/');
            auto parent = doc.path.substr(0, slash ? slash : 1);
            if (!location.line || location.report) {
                // lstat of the final component alone would follow directory
                // links earlier in an absolute (non-portable) manifest path.
                for (size_t at = 1; at <= slash; ++at) {
                    if (doc.path[at] != '/' || doc.path[at - 1] == '/') continue;
                    struct stat part{};
                    if (lstat(doc.path.substr(0, at).c_str(), &part)) return "Missing or inaccessible document";
                    if (S_ISLNK(part.st_mode)) { errno = ELOOP; return "Symlinks are not allowed in project paths"; }
                    if (!S_ISDIR(part.st_mode)) { errno = ENOTDIR; return "Cannot verify file or folder"; }
                }
            }
            if (szpont_lversion(parent.c_str(), &doc.parent) || szpont_lversion(doc.path.c_str(), &doc.version))
                return "Missing or inaccessible document";
        }
        if (lstat(doc.path.c_str(), &doc.identity)) return "Missing or inaccessible document";
        if (!location.line && S_ISDIR(doc.identity.st_mode)) {
            if (!project) {
                SzpontDesktop::OpenCollectionRoot root;
                if (!root.prepare(doc.path.c_str(), true)) return "Cannot verify file or folder";
                doc.path = root.path();
                doc.version = root.version();
                auto slash = doc.path.rfind('/');
                if (szpont_lversion(doc.path.substr(0, slash ? slash : 1).c_str(), &doc.parent))
                    return "Cannot verify file or folder";
            }
            for (const auto &other : folders)
                if (SzpontDesktop::DocumentLaunch::same_object(other.version, doc.version)) {
                    errno = EINVAL;
                    return "Duplicate folder";
                }
            folders.push_back({std::move(doc.path), doc.version, doc.parent});
            return nullptr;
        }
        if (!S_ISREG(doc.identity.st_mode)) { errno = EINVAL; return "Not a regular file"; }
        if (doc.inspect().change != DiskChange::Unchanged) return "Cannot verify file or folder";
        if (location.encoding && !location.report && (!SzpontDesktop::DocumentLaunch::same_object(expected, doc.version) ||
                                  expected.changes != doc.version.changes))
            return "Document changed or replaced. Review matches again.";
        for (size_t i = 0; i < files.size(); ++i) {
            const auto &file = files[i];
            const bool same = SzpontDesktop::DocumentLaunch::same_object(file.version, doc.version);
            if (!same && file.path != doc.path) continue;
            if (!location.line) { errno = EINVAL; return "Duplicate document"; }
            if (!same || file.version.changes != doc.version.changes) return "Document changed while reading list";
            if (location.report && positions[i].front().encoding != location.encoding)
                return "Conflicting encodings. Select one interpretation.";
            positions[i].push_back(location);
            return nullptr;
        }
        files.push_back({std::move(doc.path), doc.version, doc.parent});
        if (location.line) positions.push_back({location});
        return nullptr;
    }
};

} // namespace SzpontEdit
