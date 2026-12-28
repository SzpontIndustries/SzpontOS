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

struct JournalFile;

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
    // change how the editor interprets the entire file.
    static constexpr size_t document_limit = 16 * 1024 * 1024;
    size_t read_budget = 64 * 1024 * 1024;
    enum class Result { Unattempted, Opened, Failed, Conflict, Resolved, Starting };
    struct Row {
        size_t ordinal{};
        // One receipt per dispatch, including attempts before relocation. A
        // pending receipt on disk is never evidence that exec failed.
        enum class Receipt : unsigned char { Pending, Failed, Unknown, Opened };
        struct Attempt { bool editor; Receipt receipt; };
        std::vector<Attempt> attempts;
        void starting() {
            attempts.push_back({in_editor, Receipt::Pending});
            error.clear();
            result = Result::Starting;
        }
        void finish(Receipt receipt) {
            if (!attempts.empty() && attempts.back().receipt == Receipt::Pending)
                attempts.back().receipt = receipt;
        }
        std::string source, path, position, error;
        std::string directory, hint, encoding, context;
        size_t nano_column{};
        bool bom{}, in_editor{}, non_ascii{}, unsafe_breaks{}, zero_width_hit{};
        file_version_t version{}, parent{};
        long line{}, column{};
        bool selected{}, duplicate{}, another_position{}, verified{};
        bool queued{}, ambiguous{};
        Result result{Result::Unattempted};
        std::string version_error(const file_version_t &current) const {
            if (!SzpontDesktop::DocumentLaunch::same_object(version, current)) return "Document replaced";
            return version.changes == current.changes ? "" : "Document changed";
        }
        void conflict(std::string reason) {
            error = std::move(reason);
            result = Result::Conflict;
            selected = false;
        }
        void unconfirmed() {
            finish(Receipt::Unknown);
            ambiguous = true;
            conflict("Launch unconfirmed; check for an open editor");
        }
        bool selectable(bool report) const {
            return verified && !duplicate && (result == Result::Resolved ||
                (report ? result == Result::Failed : error.empty() && result == Result::Unattempted));
        }
        const char *nano_barrier(bool utf8_locale) const {
            if (!verified || bom || encoding != "UTF-8") return "Preserve encoding";
            if (unsafe_breaks) return "Nonstandard line endings";
            if (non_ascii && !utf8_locale) return "Nano locale is not UTF-8";
            if (zero_width_hit) return "Zero-width position";
            if (line && !nano_column) return "Invalid line or column";
            return nullptr;
        }
        std::string nano_position() const {
            return "+" + std::to_string(line) + "," + std::to_string(nano_column);
        }
        auto key() const { return std::make_tuple(version.filesystem, version.inode, version.generation); }
    };
    DocumentTarget target;
    std::string list, list_directory, base_source, title;
    file_version_t version{}, list_parent{};
    SessionDirectory base;
    std::vector<Row> rows;
    using Hits = std::vector<Row *>;
    // Built only after parsing; rows never move during dispatch or a retry.
    std::deque<Hits> editor_batches;
    size_t cursor{};
    bool report{}, editor{}, positioned{}, rooted{};
    bool versioned_input{}, recovering{}, missing_list{}, journal_failed{};
    file_version_t queue_revision{};
    std::shared_ptr<JournalFile> lease;
    std::atomic<bool> cancelled{}, done{};
    pthread_t worker{};
    std::string problem;

    // A review owns its scan results. Only explicit acceptance replaces a row
    // in the original import, whose dispatch queues and receipts stay intact.
    std::shared_ptr<DocumentSetImport> original;
    size_t record{};
    int return_index{};
    std::string replacement;

    bool current_base() const {
        char resolved[PATH_MAX];
        file_version_t token{};
        return realpath(base_source.c_str(), resolved) && base.path == resolved &&
               !szpont_lversion(resolved, &token) &&
               SzpontDesktop::DocumentLaunch::same_object(base.identity, token);
    }

    bool current_list() const {
        file_version_t token{};
        if (szpont_lversion(list_directory.c_str(), &token) ||
            !SzpontDesktop::DocumentLaunch::same_object(list_parent, token)) return false;
        if (missing_list) return szpont_lversion(list.c_str(), &token) && errno == ENOENT;
        return inspect(list, token) &&
               SzpontDesktop::DocumentLaunch::same_object(version, token) && version.changes == token.changes;
    }

    static bool metadata(std::string_view field, Row &row) {
        auto colon = field.find(':');
        // An empty hint requests automatic decoding, not an unversioned record.
        if (colon == field.npos || field.size() != colon + 65 ||
            (colon && !SzpontDesktop::DocumentLaunch::position_encoding(field.substr(0, colon)))) return false;
        const auto hint = field.substr(0, colon);
        field.remove_prefix(colon + 1);
        file_version_t v{};
        for (auto word : {&v.filesystem, &v.inode, &v.generation, &v.changes}) {
            auto end = field.data() + 16;
            auto result = std::from_chars(field.data(), end, *word, 16);
            if (result.ec != std::errc{} || result.ptr != end) return false;
            field.remove_prefix(16);
        }
        if (!v.filesystem || !v.generation) return false;
        row.hint = hint;
        row.version = v;
        return true;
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
        file_version_t named{};
        return ok && !szpont_lversion(path.c_str(), &named) &&
               SzpontDesktop::DocumentLaunch::same_object(token, named) && token.changes == named.changes;
    }

    std::string parse(std::string_view bytes, bool positions, bool rooted) {
        namespace Launch = SzpontDesktop::DocumentLaunch;
        positioned = positions;
        const bool versioned = positions && !bytes.empty() && !bytes.front();
        versioned_input = versioned;
        if (versioned) {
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
            if (!take(name) || (positions && (!take(line) || !take(column))) || (versioned && !take(details)))
                return "Incomplete NUL record #" + std::to_string(rows.size() + 1);
            auto &row = rows.emplace_back();
            row.ordinal = rows.size();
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
                if (versioned && !metadata(details, row)) {
                    row.error = "Invalid position metadata";
                    continue;
                }
            }
            if (rooted && (name.front() == '/' || ("/" + row.source + "/").find("/../") != std::string::npos)) {
                row.error = "Expected relative path beneath base";
                continue;
            }
            if (name.front() != '/') row.source = base.path + (base.path == "/" ? "" : "/") + row.source;
            if (row.source.size() >= PATH_MAX) {
                row.error = "Invalid path";
                continue;
            }
            resolve(row, rooted, versioned);
            // Only structurally valid records can be repaired. Never persist
            // control characters introduced by a symlink target.
            if (row.error == "Invalid path") row.path.clear();
            row.queued = true;
        }
        return rows.empty() ? "Empty document list." : "";
    }

    void resolve(Row &row, bool confined, bool versioned) const {
        char resolved[PATH_MAX];
        if (!realpath(row.source.c_str(), resolved)) {
            row.conflict("Document inaccessible");
            return;
        }
        row.path = resolved;
        row.directory = row.path.substr(0, std::max<size_t>(1, row.path.rfind('/')));
        file_version_t current{};
        // A symlink can introduce controls even when the record itself is clean.
        if (!SzpontUI::Utf8::valid(row.path) || std::any_of(row.path.begin(), row.path.end(),
                [](unsigned char c) { return c < 32 || c == 127; })) row.error = "Invalid path";
        else if (confined && base.path != "/" && row.path.find(base.path + "/") != 0)
            row.error = "Outside base directory";
        else if (szpont_lversion(row.directory.c_str(), &row.parent) || !row.parent.filesystem ||
                 !row.parent.generation) row.conflict("Cannot verify parent folder");
        else if (!inspect(row.path, current)) row.conflict("Document inaccessible");
        else if (versioned) {
            if (auto error = row.version_error(current); !error.empty()) row.conflict(error);
        } else row.version = current;
    }

    void prepare_review() {
        const auto &old = original->rows[record];
        // Probe the beginning and the requested coordinate in one bounded pass.
        // Never infer the new encoding from metadata for another version.
        auto &start = rows.emplace_back();
        start.source = replacement;
        start.line = start.column = 1;
        start.position = "+1,1";
        resolve(start, rooted, false);
        if (start.error.empty() && old.version_error(start.version).empty()) start.hint = old.hint;
        if (original->positioned && (old.line != 1 || old.column != 1)) {
            Row hit = start;
            hit.line = old.line;
            hit.column = old.column;
            hit.position = old.position;
            rows.push_back(std::move(hit));
        }
    }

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
        void visit(size_t column, size_t cell, bool zero_width = false) {
            while (next < hits.size()) {
                auto row = hits[next];
                size_t y = row->line, x = row->column;
                if (y > line || (y == line && x > column)) break;
                ++next;
                if (y != line || x != column) continue;
                row->nano_column = cell;
                // actual_x() consumes zero-width scalars at the requested cell.
                row->zero_width_hit = zero_width;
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
                auto cell = nano.push(cp);
                visit(editor.push(cp), cell, cell == nano.end_column());
                for (auto &[row, left] : after) { row->context += display(cp); --left; }
                while (!after.empty() && !after.front().second) after.pop_front();
                if (before.size() == 16) before.pop_front();
                before.push_back(cp);
            }
        }
    };

    std::string scan(int fd, size_t size, const Hits &hits) {
        namespace Legacy = SzpontDesktop::LegacyText;
        std::string_view hint;
        bool automatic = false;
        for (auto row : hits) {
            if (row->hint.empty()) automatic = true;
            else if (!hint.empty() && hint != row->hint) return "Conflicting encodings";
            else hint = row->hint;
        }
        if (size > read_budget) return "Document batch read limit reached";
        // Never reinterpret a broken UTF-8 sequence as a Polish code page.
        // Only versioned SZPOS1 metadata can authorize legacy conversion.
        const auto *page = hint == "Windows-1250" ? &Legacy::windows1250 :
                           hint == "ISO-8859-2" ? &Legacy::iso88592 : nullptr;
        Szponter::DocumentDecoder decoder;
        Context context(hits);
        // nano's read_file splits on LF only and chooses one output format
        // from the first newline. Scan through EOF, even past the last hit.
        bool cr = false, bare_cr = false, lf = false, crlf = false, non_ascii = false;
        auto emit = [&](unsigned cp) {
            non_ascii |= cp >= 128;
            if (cp == '\n') {
                if (cr) crlf = true;
                else lf = true;
            } else if (cr) bare_cr = true;
            cr = cp == '\r';
            if (positioned) context.push(cp);
            return true;
        };
        size_t offset = 0;
        bool wide = false, little = false;
        do {
            if (cancelled) return {};
            auto data = decoder.data();
            size_t n = std::min(size - offset, decoder.block_size - 2);
            for (size_t got = 0; got < n;) {
                if (cancelled) return {};
                ssize_t count = pread(fd, data + got, n - got, offset + got);
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0) {
                    for (auto row : hits) row->conflict("Document inaccessible");
                    return {};
                }
                got += count;
                read_budget -= count;
            }
            const bool first = offset == 0;
            offset += n;
            if (first) {
                std::string_view block(data, n);
                if (block.substr(0, 4) == std::string_view("\xff\xfe\0\0", 4) ||
                    block.substr(0, 4) == std::string_view("\0\0\xfe\xff", 4)) return "Unsupported encoding: UTF-32";
                wide = SzpontDesktop::Utf16::has_bom(block);
                bool bom = wide || block.substr(0, 3) == "\xef\xbb\xbf";
                std::string_view encoding = bom || automatic ? "UTF-8" : hint;
                if (wide) encoding = data[0] == '\xff' ? "UTF-16LE" : "UTF-16BE";
                if (!hint.empty() && encoding != hint) return "Conflicting encodings";
                little = encoding == "UTF-16LE";
                if (!bom && (little || encoding == "UTF-16BE")) {
                    // Supply a signature to the decoder only, never to the receiver.
                    wide = true;
                    memmove(data + 2, data, n);
                    memcpy(data, little ? "\xff\xfe" : "\xfe\xff", 2);
                    n += 2;
                }
                for (auto row : hits) { row->encoding = encoding; row->bom = bom; }
            }
            if (!wide && std::any_of(data, data + n, [](unsigned char c) {
                    return c < 128 && !SzpontDesktop::Utf16::text_scalar(c);
                })) return "Binary data";
            if (page) {
                for (unsigned char c : std::string_view(data, n)) {
                    auto cp = page->decode(c);
                    if (!SzpontDesktop::Utf16::text_scalar(cp)) return "Malformed text";
                    emit(cp);
                }
            } else if (!decoder.consume(n, offset == size, emit)) {
                // All non-final reads are even-sized. Check complete units,
                // not individual zero bytes in ordinary UTF-16 text.
                if (wide) {
                    for (size_t i = 0; i + 1 < n; i += 2) {
                        unsigned a = (unsigned char)data[i], b = (unsigned char)data[i + 1];
                        if (!SzpontDesktop::Utf16::text_scalar(little ? a + 256 * b : b + 256 * a)) return "Binary data";
                    }
                }
                return "Malformed text";
            }
        } while (offset < size);
        if (positioned) context.finish();
        for (auto row : hits) {
            row->unsafe_breaks = cr || bare_cr || (lf && crlf);
            row->non_ascii = non_ascii;
            if (positioned && !row->nano_column)
                row->error = size_t(row->line) > context.line ? "Line outside document" : "Column outside line";
            else row->verified = true;
        }
        return {};
    }

    void analyze() {
        // Spend the shared budget in manifest order rather than inode order.
        std::map<decltype(rows.front().key()), size_t> indices;
        std::vector<Hits> groups;
        for (auto &row : rows) if (row.error.empty() && row.result != Result::Opened) {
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
            auto check = [&](int fd) -> std::string {
                file_version_t token{};
                if (fversion(fd, &token)) return "Document inaccessible";
                return first.version_error(token);
            };
            int fd = open(first.path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW | O_NOCTTY);
            struct stat st{};
            std::string problem = fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0
                ? "Document inaccessible" : check(fd);
            std::string error;
            for (auto row : hits) if (problem.empty()) problem = first.version_error(row->version);
            if (problem.empty()) {
                if (size_t(st.st_size) > document_limit) error = "Document exceeds 16 MiB";
                else error = scan(fd, st.st_size, hits);
                problem = check(fd);
            }
            if (fd >= 0) close(fd);
            for (auto row : hits) {
                if (!problem.empty()) row->conflict(problem);
                else if (!error.empty()) row->error = error;
            }
        }
        std::map<decltype(rows.front().key()), std::set<std::pair<long, long>>> seen;
        for (auto &row : rows) if (row.error.empty() && row.result != Result::Opened) {
            auto &positions = seen[row.key()];
            row.duplicate = !positions.emplace(row.line, row.column).second;
            row.another_position = !row.duplicate && positions.size() > 1;
            row.selected = row.selectable(false);
        }
    }
};

} // namespace SzponTerm
