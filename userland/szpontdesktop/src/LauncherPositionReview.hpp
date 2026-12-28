#pragma once

#include "OpenCollectionReport.hpp"
#include "LegacyText.hpp"
#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/TextLimits.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <tuple>

namespace SzpontDesktop {

// The manifest's claim is independent of the probed candidate and of any
// later retry report. Approval binds only the candidate shown in the UI.
struct LauncherPositionReview {
    using Report = Collection::OpenCollectionReport;
    Collection::Position original;
    size_t line{}, column{}; // Draft, never written until approved.
    bool approved{}, confirmable{}, unsupported{};

    size_t requested_line() const { return line ? line : original.line; }
    size_t requested_column() const { return column ? column : original.column; }

    bool edit(std::string_view pair) {
        auto colon = pair.find(':');
        size_t l = 0, c = 0;
        if (colon == pair.npos || !original.number(pair.substr(0, colon), l) ||
            !original.number(pair.substr(colon + 1), c)) return false;
        line = l;
        column = c;
        approved = confirmable = false;
        return true;
    }

    template<class Field>
    bool parse(Field field, bool versioned) {
        original.line_field = field();
        original.column_field = field();
        if (!original.number(original.line_field, original.line) ||
            !original.number(original.column_field, original.column)) return false;
        if (!versioned) return true;
        auto metadata = field();
        auto colon = metadata.find(':');
        if (colon == metadata.npos || metadata.size() != colon + 65) return false;
        auto name = metadata.substr(0, colon);
        if (name.empty() || DocumentLaunch::position_encoding(name)) return original.parse_metadata(metadata);
        // Unknown encodings can be skipped independently, but malformed
        // version tokens still invalidate the stream. Never journal this row.
        unsupported = true;
        auto token = metadata.substr(colon + 1);
        return token.substr(0, 16) != "0000000000000000" &&
               token.find_first_not_of("0123456789abcdefABCDEF") == token.npos;
    }

    bool automatic() const { return !original.metadata.empty() && original.encoding.empty(); }

    const std::string &encoding() const { return automatic() ? result.detected : original.encoding; }

    std::string label() const {
        if (!automatic()) return original.encoding;
        return result.detected.empty() ? "Auto" : "Auto → " + result.detected;
    }

    void pin_encoding(Collection::Position &pos) const {
        if (!automatic()) return;
        pos.encoding = encoding();
        pos.metadata = pos.encoding + original.metadata;
    }

    void export_to(Report::Item &item, bool dispatch) const {
        auto &pos = item.position;
        pos = original;
        if (dispatch && approved && line) {
            pos.line_field = std::to_string(pos.line = line);
            pos.column_field = std::to_string(pos.column = column);
        }
        if (pos.metadata.empty()) return;
        if (!dispatch || (!approved && !pos.matches(item.file))) {
            // A pending stale row must never store the new file as if it
            // matched the immutable metadata in a collection-report/5.
            if (!pos.matches(item.file)) item.file = pos.expected;
            return;
        }
        pin_encoding(pos);
        if (pos.matches(item.file)) return;
        pos.expected = item.file;
        pos.metadata = pos.encoding + ':';
        for (auto word : {item.file.filesystem, item.file.inode, item.file.generation, item.file.changes})
            DocumentLaunch::append_word(pos.metadata, word);
    }

    static bool accepts(const XdgApp &app, bool positioned, bool versioned) {
        if (!app.document_batch_size()) return false;
        if (!positioned) return true;
        auto format = app.position_format();
        return versioned ? format == XdgApp::PositionFormat::SzpontEdit : format != XdgApp::PositionFormat::Unsupported;
    }

    static void infer_text(XdgCli::Document &doc) {
        if (!doc.mime.empty()) return;
        auto name = doc.path.substr(doc.path.rfind('/') + 1);
        auto named = XdgRegistry::document_type(name, "");
        if (named == "text/plain" || XdgRegistry::document_parent(named) == "text/plain") doc.mime = named;
        else if (named.empty() && (name.size() < 8 || strcasecmp(name.c_str() + name.size() - 8, ".desktop")))
            doc.mime = "text/plain";
    }

    struct Result {
        Report::Reason reason{Report::Unsent};
        std::string problem, context, detected;
        bool out_of_range{};
    } result;

    static bool decode(std::string &bytes, std::string_view encoding, std::string &text, bool &too_large) {
        text.reserve(bytes.size());
        bool cr = false;
        auto emit = [&](unsigned cp) {
            if (!(cr && cp == '\n')) {
                size_t width = cp < 128 ? 1 : cp < 2048 ? 2 : cp < 65536 ? 3 : 4;
                if (width > SzpontUI::max_text_bytes - text.size()) {
                    too_large = true;
                    return false;
                }
                if (cp < 128) text += cp == '\r' ? '\n' : char(cp);
                else text += SzpontUI::Utf8::encode(cp);
            }
            cr = cp == '\r';
            return true;
        };
        bool utf8_bom = bytes.compare(0, 3, "\xef\xbb\xbf") == 0;
        if (encoding == "UTF-8") {
            if (!SzpontUI::Utf8::valid(bytes)) return false;
            for (size_t i = utf8_bom ? 3 : 0; i < bytes.size();) {
                auto cp = SzpontUI::StringUtils::decode_utf8(bytes, i);
                if (!Utf16::text_scalar(cp) || !emit(cp)) return false;
            }
            return true;
        }
        if (utf8_bom) return false;
        if (encoding == "UTF-16LE" || encoding == "UTF-16BE") {
            const char *bom = encoding == "UTF-16LE" ? "\xff\xfe" : "\xfe\xff";
            bool raw = !Utf16::has_bom(bytes);
            if (raw) bytes.insert(0, bom);
            bool ok = bytes.front() == *bom && Utf16::read_text(bytes, bytes.size(), emit);
            if (raw) bytes.erase(0, 2);
            return ok;
        }
        if (Utf16::has_bom(bytes)) return false;
        auto &page = encoding == "Windows-1250" ? LegacyText::windows1250 : LegacyText::iso88592;
        for (unsigned char byte : bytes) {
            auto cp = page.decode(byte);
            if (!cp || !emit(cp)) return false;
        }
        return true;
    }

    struct Request { size_t line, column; Result *out; };

    // Walk sorted requests, not the manifest itself. TextArea::at_column
    // stops before a tab if the requested column lies inside its expansion.
    static void locate(std::string_view text, std::vector<Request> &requests) {
        std::sort(requests.begin(), requests.end(), [](auto &a, auto &b) {
            return std::tie(a.line, a.column) < std::tie(b.line, b.column);
        });
        size_t line = 1, column = 1, start = 0, at = 0, end = text.find('\n');
        for (auto &r : requests) {
            while (line < r.line && end != text.npos) {
                start = at = end + 1;
                end = text.find('\n', start);
                ++line;
                column = 1;
            }
            auto &out = *r.out;
            if (line < r.line) {
                out.out_of_range = true;
                out.reason = Report::Recognition;
                out.problem = shell_text("Missing line · last: ", "Brak wiersza · ostatni: ") + std::to_string(line);
                continue;
            }
            size_t limit = end == text.npos ? text.size() : end;
            while (at < limit && column < r.column) {
                size_t next = column + (text[at] == '\t' ? 4 - (column - 1) % 4 : 1);
                if (next > r.column) break;
                at = SzpontUI::Utf8::next_grapheme(text, at);
                column = next;
            }
            if (at == limit && column < r.column) {
                out.out_of_range = true;
                out.reason = Report::Recognition;
                out.problem = shell_text("Column past end · last: ", "Kolumna poza końcem · ostatnia: ") + std::to_string(column);
                continue;
            }
            // Bound both byte count and display length even for very long
            // combining sequences. Never clip through a UTF-8 character.
            size_t left = at, right = at;
            for (int i = 0; i < 16 && left > start; ++i) left = SzpontUI::Utf8::previous(text, left);
            for (int i = 0; i < 20 && right < limit; ++i) right = SzpontUI::Utf8::next(text, right);
            if (left > start) out.context = "…";
            out.context += text.substr(left, at - left);
            out.context += "┃";
            out.context += text.substr(at, right - at);
            if (right < limit) out.context += "…";
            std::string visible;
            for (char c : out.context) {
                if (c == '\t') visible += "→";
                else if (c == '\f') visible += "␌";
                else visible += c;
            }
            out.context = std::move(visible);
        }
    }

    static Report::Reason read_document(const std::string &path, const file_version_t &v, std::string &bytes, bool &too_large) {
        int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NOCTTY | O_NONBLOCK);
        if (fd < 0) return Report::issue(errno, Report::Recognition);
        auto current = [&] {
            file_version_t now{};
            return !fversion(fd, &now) && DocumentLaunch::same_object(now, v) && now.changes == v.changes;
        };
        struct stat st{};
        bool valid = current() && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0;
        if (valid && size_t(st.st_size) > SzpontUI::max_text_bytes) {
            close(fd);
            too_large = true;
            return Report::Recognition;
        }
        if (valid) bytes.resize(st.st_size);
        for (size_t offset = 0; offset < bytes.size();) {
            auto n = read(fd, bytes.data() + offset, bytes.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { valid = false; break; }
            offset += n;
        }
        bool stable = current();
        if (close(fd)) valid = false;
        if (!stable) return Report::Changed;
        return valid ? Report::Unsent : Report::Recognition;
    }

    struct Batch {
        struct Document {
            std::string path;
            file_version_t version{};
            std::map<std::string, std::vector<Request>> requests;
        };
        using Key = std::tuple<unsigned long, unsigned long, unsigned long, unsigned long>;
        static Key revision(const file_version_t &v) { return {v.filesystem, v.inode, v.generation, v.changes}; }
        struct Interpretation {
            std::string encoding;
            bool conflict{};
        };
        std::map<Key, Interpretation> interpretations;
        void include(const file_version_t &v, const LauncherPositionReview &position) {
            auto [it, fresh] = interpretations.try_emplace(revision(v), Interpretation{position.encoding()});
            if (!fresh && it->second.encoding != position.encoding()) it->second.conflict = true;
        }
        bool conflicting(const file_version_t &v) const {
            auto it = interpretations.find(revision(v));
            return it != interpretations.end() && it->second.conflict;
        }
        std::map<Key, Document> documents;
        std::map<std::pair<Key, std::string>, std::string> types;

        bool probe(XdgCli::Document &doc) {
            auto &v = doc.version;
            auto key = std::make_pair(Key{v.filesystem, v.inode, v.generation, v.changes}, doc.path);
            auto it = types.find(key);
            if (it != types.end()) {
                doc.mime = it->second;
                return doc.current();
            }
            if (!doc.probe(doc.mime)) return false;
            types.emplace(std::move(key), doc.mime);
            return true;
        }

        void add(const XdgCli::Document &doc, LauncherPositionReview &position) {
            auto &v = doc.version;
            auto &d = documents[revision(v)];
            d.path = doc.path;
            d.version = v;
            d.requests[position.original.encoding].push_back({position.requested_line(), position.requested_column(), &position.result});
        }

        void check(const std::atomic<bool> *stop = nullptr) {
            for (auto &[key, doc] : documents) {
                if (stop && *stop) return;
                std::string bytes;
                bool too_large = false;
                auto status = read_document(doc.path, doc.version, bytes, too_large);
                // Resolve automatic requests once per snapshot, then share the
                // decoder and coordinate walk with matching explicit hits.
                if (auto automatic = doc.requests.extract(""); !automatic.empty()) {
                    auto name = !Utf16::has_bom(bytes) ? "UTF-8" : bytes.front() == '\xff' ? "UTF-16LE" : "UTF-16BE";
                    auto &group = doc.requests[name];
                    group.insert(group.end(), automatic.mapped().begin(), automatic.mapped().end());
                }
                for (auto &[encoding, requests] : doc.requests) {
                    std::string text;
                    bool overflow = too_large;
                    if (status == Report::Unsent && decode(bytes, encoding, text, overflow)) {
                        for (auto &request : requests) request.out->detected = encoding;
                        locate(text, requests);
                    }
                    else for (auto &request : requests) {
                        auto &out = *request.out;
                        out.reason = overflow ? Report::Recognition : status == Report::Unsent ? Report::Encoding : status;
                        out.problem = overflow ? shell_text("Text exceeds 2 MiB", "Tekst przekracza 2 MiB") :
                            out.reason == Report::Encoding ? shell_text("Invalid encoding", "Błędne kodowanie") :
                            status == Report::Changed ? shell_text("Version changed", "Zmieniona wersja") :
                            status == Report::Denied ? shell_text("Access denied", "Brak dostępu") :
                            status == Report::Missing ? shell_text("Missing file", "Brak pliku") :
                            shell_text("Read failed", "Błąd odczytu");
                    }
                }
            }
        }
    };
};
} // namespace SzpontDesktop
