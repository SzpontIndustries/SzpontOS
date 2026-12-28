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
    bool approved{}, confirmable{}, unsupported{};

    template<class Field>
    bool parse(Field field, bool versioned) {
        original.line_field = field();
        original.column_field = field();
        if (!original.number(original.line_field, original.line) ||
            !original.number(original.column_field, original.column)) return false;
        if (!versioned) return true;
        auto metadata = field();
        auto colon = metadata.find(':');
        if (!colon || colon == metadata.npos || metadata.size() != colon + 65) return false;
        auto name = metadata.substr(0, colon);
        if (DocumentLaunch::position_encoding(name)) return original.parse_metadata(metadata);
        // Unknown encodings can be skipped independently, but malformed
        // version tokens still invalidate the stream. Never journal this row.
        unsupported = true;
        auto token = metadata.substr(colon + 1);
        return token.substr(0, 16) != "0000000000000000" &&
               token.find_first_not_of("0123456789abcdefABCDEF") == token.npos;
    }

    void export_to(Report::Item &item) const {
        auto &pos = item.position;
        pos = original;
        if (pos.metadata.empty()) return;
        if (!approved) {
            // A pending stale row must never store the new file as if it
            // matched the immutable metadata in a collection-report/5.
            if (!pos.matches(item.file)) item.file = pos.expected;
            return;
        }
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

    static bool decodable(std::string &bytes, std::string_view encoding) {
        size_t size = 0;
        bool cr = false;
        auto count = [&](unsigned cp) {
            if (!(cr && cp == '\n')) size += cp < 128 ? 1 : cp < 2048 ? 2 : cp < 65536 ? 3 : 4;
            cr = cp == '\r';
            return size <= SzpontUI::max_text_bytes;
        };
        bool utf8_bom = bytes.compare(0, 3, "\xef\xbb\xbf") == 0;
        if (encoding == "UTF-8") {
            if (!SzpontUI::Utf8::valid(bytes)) return false;
            for (size_t i = 0; i < bytes.size();)
                if (!Utf16::text_scalar(SzpontUI::StringUtils::decode_utf8(bytes, i))) return false;
            return true;
        }
        if (utf8_bom) return false;
        if (encoding == "UTF-16LE" || encoding == "UTF-16BE") {
            const char *bom = encoding == "UTF-16LE" ? "\xff\xfe" : "\xfe\xff";
            if (!Utf16::has_bom(bytes)) bytes.insert(0, bom);
            return bytes.front() == *bom && Utf16::read_text(bytes, bytes.size(), count);
        }
        if (Utf16::has_bom(bytes)) return false;
        auto &page = encoding == "Windows-1250" ? LegacyText::windows1250 : LegacyText::iso88592;
        for (unsigned char byte : bytes) {
            auto cp = page.decode(byte);
            if (!cp || !count(cp)) return false;
        }
        return true;
    }

    // Cache only for a single pass. Hard links and repeated coordinates
    // share a decode, but every path is still checked against its own parent.
    using Cache = std::map<std::tuple<unsigned long, unsigned long, unsigned long, unsigned long, std::string>, Report::Reason>;
    static Report::Reason check(const XdgCli::Document &doc, const std::string &encoding, Cache &cache) {
        auto &v = doc.version;
        auto key = std::make_tuple(v.filesystem, v.inode, v.generation, v.changes, encoding);
        auto known = cache.find(key);
        if (known != cache.end()) return known->second;
        int fd = open(doc.path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NOCTTY | O_NONBLOCK);
        if (fd < 0) return Report::issue(errno, Report::Recognition);
        auto current = [&] {
            file_version_t now{};
            return !fversion(fd, &now) && DocumentLaunch::same_object(now, v) && now.changes == v.changes;
        };
        struct stat st{};
        bool valid = current() && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0 &&
                     size_t(st.st_size) <= SzpontUI::max_text_bytes;
        std::string bytes;
        if (valid) bytes.resize(st.st_size);
        for (size_t offset = 0; offset < bytes.size();) {
            auto n = read(fd, bytes.data() + offset, bytes.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { valid = false; break; }
            offset += n;
        }
        bool stable = current();
        if (close(fd) || !stable) return Report::Changed;
        if (!valid) return Report::Recognition;
        auto result = decodable(bytes, encoding) ? Report::Unsent : Report::Encoding;
        cache.emplace(std::move(key), result);
        return result;
    }
};
} // namespace SzpontDesktop
