#pragma once

#include "TerminalTabs.hpp"
#include "../szpontdesktop/include/DocumentLaunch.hpp"
#include "../szponter/DocumentSearch.hpp"
#include <algorithm>
#include <atomic>
#include <deque>
#include <pthread.h>
#include <charconv>
#include <fcntl.h>
#include <limits.h>
#include <string_view>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>

namespace SzponTerm {

struct DocumentTarget {
    // Anchor the tab by its first pane, as in saved layouts, and pin the selected PTY separately.
    std::weak_ptr<SzpontTerminal::TerminalWidget> first, view;
    int tab{-1};
    size_t pane{};
    pid_t leader{}, foreground{};
};

struct DocumentSetImport {
    static constexpr size_t byte_limit = 512 * 1024, record_limit = 1024;
    // Never approve a prefix: a binary tail or a later encoding error can
    // change how the editor interprets the entire file. Charge retries too.
    static constexpr size_t document_limit = 16 * 1024 * 1024;
    size_t read_budget = 64 * 1024 * 1024;
    enum class Result { Unattempted, Opened, Failed, Conflict };
    struct Row {
        std::string source, path, position, error;
        std::string directory, encoding, context;
        size_t nano_column{};
        bool bom{}, in_editor{};
        file_version_t version{}, parent{};
        long line{}, column{};
        bool selected{}, duplicate{};
        Result result{Result::Unattempted};
        bool selectable(bool report) const {
            return report ? result == Result::Failed : error.empty() && result == Result::Unattempted;
        }
        auto key() const { return std::make_tuple(version.filesystem, version.inode, version.generation); }
    };
    DocumentTarget target;
    std::string list, list_directory, base_source, title;
    file_version_t version{}, list_parent{};
    SessionDirectory base;
    std::vector<Row> rows;
    size_t cursor{};
    bool report{}, editor{}, positioned{}, rooted{};
    std::atomic<bool> cancelled{}, done{};
    pthread_t worker{};
    std::string problem;

    bool current_base() const {
        char resolved[PATH_MAX];
        file_version_t token{};
        return realpath(base_source.c_str(), resolved) && base.path == resolved &&
               !szpont_lversion(resolved, &token) &&
               SzpontDesktop::DocumentLaunch::same_object(base.identity, token);
    }

    bool current_list() const {
        file_version_t token{};
        return !szpont_lversion(list_directory.c_str(), &token) &&
               SzpontDesktop::DocumentLaunch::same_object(list_parent, token) && inspect(list, token) &&
               SzpontDesktop::DocumentLaunch::same_object(version, token) && version.changes == token.changes;
    }

    static bool metadata(std::string_view field, Row &row) {
        auto colon = field.find(':');
        if (colon == field.npos || field.size() != colon + 65 ||
            !SzpontDesktop::DocumentLaunch::position_encoding(field.substr(0, colon))) return false;
        row.encoding = field.substr(0, colon);
        field.remove_prefix(colon + 1);
        auto &v = row.version;
        for (auto word : {&v.filesystem, &v.inode, &v.generation, &v.changes}) {
            auto end = field.data() + 16;
            auto result = std::from_chars(field.data(), end, *word, 16);
            if (result.ec != std::errc{} || result.ptr != end) return false;
            field.remove_prefix(16);
        }
        return v.filesystem && v.generation;
    }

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
        namespace Launch = SzpontDesktop::DocumentLaunch;
        positioned = positions;
        bool encoded = positions && !bytes.empty() && !bytes.front();
        if (encoded) {
            if (bytes.substr(0, Launch::position_header.size()) != Launch::position_header)
                return "Invalid position metadata";
            bytes.remove_prefix(Launch::position_header.size());
        }
        auto take = [&](std::string_view &field) {
            auto end = bytes.find('\0');
            if (end == bytes.npos) return false;
            field = bytes.substr(0, end);
            bytes.remove_prefix(end + 1);
            return true;
        };
        while (!bytes.empty()) {
            if (cancelled) return {};
            if (rows.size() == record_limit) return "Document list exceeds 1024 records.";
            std::string_view name, line, column, details;
            if (!take(name) || (positions && (!take(line) || !take(column))) || (encoded && !take(details)))
                return "Incomplete NUL record #" + std::to_string(rows.size() + 1);
            auto &row = rows.emplace_back();
            if (name.empty() || name.size() >= PATH_MAX || !SzpontUI::Utf8::valid(std::string(name)) ||
                std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; })) {
                row.error = "Invalid path";
                continue;
            }
            row.source = name;
            if (positions) {
                if (!coordinate(line, row.line) || !coordinate(column, row.column)) {
                    row.error = "Invalid line or column";
                    continue;
                }
                row.position = "+" + std::to_string(row.line) + "," + std::to_string(row.column);
                if (encoded && !metadata(details, row)) {
                    row.error = "Invalid position metadata";
                    continue;
                }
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
            row.directory = row.path.substr(0, std::max<size_t>(1, row.path.rfind('/')));
            file_version_t current{};
            // A symlink can introduce controls even when the record itself is clean.
            if (!SzpontUI::Utf8::valid(row.path) || std::any_of(row.path.begin(), row.path.end(),
                    [](unsigned char c) { return c < 32 || c == 127; })) row.error = "Invalid path";
            else if (rooted && base.path != "/" && row.path.find(base.path + "/") != 0)
                row.error = "Outside base directory";
            else if (szpont_lversion(row.directory.c_str(), &row.parent) || !row.parent.filesystem ||
                     !row.parent.generation) row.error = "Cannot verify parent folder";
            else if (!inspect(row.path, current)) row.error = "Not a readable file";
            else if (encoded && (!Launch::same_object(current, row.version) || current.changes != row.version.changes)) {
                row.error = "File changed or unavailable";
                row.result = Result::Conflict;
            }
            else row.version = current;
        }
        return rows.empty() ? "Empty document list." : "";
    }

    using Hits = std::vector<Row *>;
    // Keep only the preceding 16 scalars and a short suffix per hit, even
    // for a single very long line. Visit equal positions in manifest order.
    struct Context {
        const Hits &hits;
        size_t next{}, line{1};
        Szponter::EditorColumn editor;
        Szponter::NanoColumn nano;
        std::deque<unsigned> before;
        std::deque<std::pair<Row *, unsigned>> after;
        bool cr{};

        explicit Context(const Hits &rows) : hits(rows) {
            for (auto row : hits) { row->context.clear(); row->nano_column = 0; }
        }
        static std::string display(unsigned cp) {
            return SzpontUI::Utf8::encode(cp == '\t' ? 0x21e5 : cp == '\f' ? ' ' : cp);
        }
        void visit(size_t column, size_t cell) {
            while (next < hits.size()) {
                auto row = hits[next];
                size_t y = row->line, x = row->column;
                if (y > line || (y == line && x > column)) break;
                ++next;
                if (y != line || x != column) continue;
                row->nano_column = cell;
                for (auto cp : before) row->context += display(cp);
                row->context += "▏";
                after.emplace_back(row, 32);
            }
        }
        void finish() {
            visit(editor.end_column(), nano.end_column());
            // A past-EOL hit must not hide the first hit on the next line.
            while (next < hits.size() && size_t(hits[next]->line) == line) ++next;
        }
        void push(unsigned cp) {
            if (next == hits.size() && after.empty()) return;
            if (cr && cp == '\n') { cr = false; return; }
            cr = cp == '\r';
            if (cr || cp == '\n') {
                finish();
                ++line;
                editor = {}; nano = {};
                before.clear(); after.clear();
            } else if (!after.empty() || (next < hits.size() && size_t(hits[next]->line) == line)) {
                visit(editor.push(cp), nano.push(cp));
                for (auto &[row, left] : after) { row->context += display(cp); --left; }
                while (!after.empty() && !after.front().second) after.pop_front();
                if (before.size() == 16) before.pop_front();
                before.push_back(cp);
            }
        }
    };

    std::string scan(int fd, size_t size, const Hits &hits) {
        namespace Legacy = SzpontDesktop::LegacyText;
        const auto hint = hits.front()->encoding;
        std::string encoding;
        bool bom = false, retry = false, binary = false;
        std::string failure;
        size_t polish = 0, last_line = 0;
        auto decode = [&](const Legacy::CodePage *page) {
            if (cancelled || !failure.empty() || binary) return false;
            if (size > read_budget) {
                failure = "Document batch read limit reached";
                return false;
            }
            const bool explicit_page = page && !hint.empty();
            Szponter::DocumentDecoder decoder(explicit_page ? nullptr : page);
            Context context(hits);
            polish = 0;
            encoding = !page ? "UTF-8" : page == &Legacy::windows1250 ? "Windows-1250" : "ISO-8859-2";
            auto emit = [&](unsigned cp) {
                if (!cp) return false;
                if (page && cp >= 128 && std::u32string_view(U"ĄĆĘŁŃÓŚŹŻąćęłńóśźż").find(cp) != std::string_view::npos) ++polish;
                if (positioned) context.push(cp);
                return true;
            };
            size_t offset = 0;
            do {
                if (cancelled) return false;
                auto data = decoder.data();
                size_t n = std::min(size - offset, decoder.block_size - 2);
                for (size_t got = 0; got < n;) {
                    if (cancelled) return false;
                    ssize_t count = pread(fd, data + got, n - got, offset + got);
                    if (count < 0 && errno == EINTR) continue;
                    if (count <= 0) { failure = "Not a readable file"; return false; }
                    got += count;
                    read_budget -= count;
                }
                size_t prefix = 0;
                if (!offset) {
                    std::string_view block(data, n);
                    if (block.substr(0, 4) == std::string_view("\xff\xfe\0\0", 4) ||
                        block.substr(0, 4) == std::string_view("\0\0\xfe\xff", 4)) {
                        failure = "Unsupported encoding: UTF-32";
                        return false;
                    }
                    bool wide = SzpontDesktop::Utf16::has_bom(block);
                    bom = wide || block.substr(0, 3) == "\xef\xbb\xbf";
                    if (page && bom) { failure = "Conflicting encodings"; return false; }
                    if (wide) encoding = data[0] == '\xff' ? "UTF-16LE" : "UTF-16BE";
                    else if (!bom && (hint == "UTF-16LE" || hint == "UTF-16BE")) {
                        // The shared decoder expects a signature even for explicitly tagged raw UTF-16.
                        encoding = hint;
                        prefix = 2;
                        memmove(data + 2, data, n);
                        memcpy(data, hint == "UTF-16LE" ? "\xff\xfe" : "\xfe\xff", 2);
                    }
                    if (!hint.empty() && encoding != hint) { failure = "Conflicting encodings"; return false; }
                }
                offset += n;
                if (encoding != "UTF-16LE" && encoding != "UTF-16BE" &&
                    std::any_of(data, data + n, [](unsigned char c) {
                        return c < 128 && !SzpontDesktop::Utf16::text_scalar(c);
                    })) {
                    binary = true;
                    return false;
                }
                if (explicit_page) {
                    for (unsigned char c : std::string_view(data, n)) if (!emit(page->decode(c))) return false;
                } else if (!decoder.consume(n + prefix, offset == size, emit)) {
                    retry = decoder.may_retry_legacy();
                    return false;
                }
            } while (offset < size);
            if (positioned) context.finish();
            last_line = context.line;
            return true;
        };
        bool valid = decode(hint == "Windows-1250" ? &Legacy::windows1250 :
                            hint == "ISO-8859-2" ? &Legacy::iso88592 : nullptr);
        if (!valid && retry && hint.empty()) {
            bool windows = decode(&Legacy::windows1250);
            auto score = polish;
            valid = decode(&Legacy::iso88592);
            if (windows && (!valid || score >= polish)) valid = decode(&Legacy::windows1250);
        }
        if (!failure.empty()) return failure;
        if (binary) return "Binary data";
        if (!valid) return "Unsupported encoding or malformed text";
        for (auto row : hits) {
            row->encoding = encoding;
            row->bom = bom;
            if (positioned && !row->nano_column)
                row->error = size_t(row->line) > last_line ? "Line outside document" : "Column outside line";
        }
        return {};
    }

    void analyze() {
        // Spend the shared budget in manifest order rather than inode order.
        std::map<decltype(rows.front().key()), size_t> indices;
        std::vector<Hits> groups;
        for (auto &row : rows) if (row.error.empty()) {
            auto [it, fresh] = indices.emplace(row.key(), groups.size());
            if (fresh) groups.emplace_back();
            groups[it->second].push_back(&row);
        }
        for (auto &hits : groups) {
            if (cancelled) return;
            std::stable_sort(hits.begin(), hits.end(), [](auto a, auto b) {
                return std::tie(a->line, a->column) < std::tie(b->line, b->column);
            });
            const auto &first = *hits.front();
            auto current = [&](int fd) {
                file_version_t token{};
                return !fversion(fd, &token) && SzpontDesktop::DocumentLaunch::same_object(first.version, token) &&
                       first.version.changes == token.changes;
            };
            int fd = open(first.path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW | O_NOCTTY);
            struct stat st{};
            bool stale = fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 || !current(fd);
            std::string error;
            for (auto row : hits) {
                if (row->version.changes != first.version.changes) stale = true;
                if (row->encoding != first.encoding) error = "Conflicting encodings";
            }
            if (!stale && error.empty()) {
                if (size_t(st.st_size) > document_limit) error = "Document exceeds 16 MiB";
                else error = scan(fd, st.st_size, hits);
            }
            if (fd >= 0) {
                if (!current(fd)) stale = true;
                close(fd);
            }
            for (auto row : hits) {
                if (stale) { row->error = "File changed or unavailable"; row->result = Result::Conflict; }
                else if (!error.empty()) row->error = error;
            }
        }
        std::set<decltype(rows.front().key())> seen;
        for (auto &row : rows) if (row.error.empty()) {
            row.duplicate = !seen.insert(row.key()).second;
            row.selected = positioned || !row.duplicate;
        }
    }
};

} // namespace SzponTerm
