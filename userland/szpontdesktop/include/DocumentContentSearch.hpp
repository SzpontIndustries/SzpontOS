#pragma once

#include "../../szponter/DocumentSearch.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <hb.h>
#include <tuple>
#include <unistd.h>
#include <wctype.h>

namespace SzpontDesktop {

struct DocumentHit {
    size_t line{}, column{};
    std::string preview;
};

// One first hit per document. Keep only a query-sized ring of source
// positions, even for a single line spanning the entire file.
class DocumentContentSearch {
public:
    static constexpr size_t max_query = 512, max_bytes = 64 * 1024 * 1024;

    explicit DocumentContentSearch(std::u32string_view query) : query_(query), prefix_(query.size()) {
        for (size_t i = 1; i < query.size(); ++i)
            prefix_[i] = advance(prefix_[i - 1], query[i]);
    }

    DocumentHit find(int fd, size_t size, const std::atomic<bool> &cancelled, bool &partial) const {
        DocumentHit hit;
        auto status = scan(fd, size, cancelled, nullptr, hit);
        if (status == ScanResult::Valid) return hit;
        if (status == ScanResult::Interrupted) partial = true;
        if (status != ScanResult::Legacy) return {};

        // Retry only BOM-less invalid UTF-8. Never combine a Unicode prefix
        // with a single-byte suffix, or mix the two possible Polish pages.
        hit = {};
        for (auto page : {&LegacyText::windows1250, &LegacyText::iso88592}) {
            DocumentHit candidate;
            status = scan(fd, size, cancelled, page, candidate);
            if (status == ScanResult::Interrupted) { partial = true; return {}; }
            if (status == ScanResult::Valid && candidate.line &&
                (!hit.line || std::tie(candidate.line, candidate.column) < std::tie(hit.line, hit.column)))
                hit = std::move(candidate);
        }
        return hit;
    }

private:
    enum class ScanResult { Valid, Binary, Legacy, Interrupted };
    const std::u32string_view query_;
    std::vector<size_t> prefix_;

    size_t advance(size_t n, char32_t cp) const {
        while (n && query_[n] != cp) n = prefix_[n - 1];
        return n + (query_[n] == cp);
    }

    ScanResult scan(int fd, size_t size, const std::atomic<bool> &cancelled,
                    const LegacyText::CodePage *page, DocumentHit &hit) const {
        constexpr size_t context = 10, preview = 80;
        struct Symbol { unsigned raw, folded; size_t column; } pending{};
        std::vector<Symbol> ring(query_.size() + context);
        Szponter::DocumentDecoder decoder(page);
        Szponter::EditorColumn columns;
        auto *unicode = hb_unicode_funcs_get_default();
        size_t count = 0, line = 1, matched = 0, shown = 0;
        bool cr = false;
        auto append = [&](unsigned cp) {
            if (shown++ < preview) hit.preview += SzpontUI::Utf8::encode(cp);
            else if (shown == preview + 1) hit.preview += "…";
        };
        auto flush = [&] {
            if (!pending.column) return;
            auto symbol = pending;
            pending = {};
            if (hit.line) {
                if (line == hit.line) append(symbol.raw);
                return;
            }
            ring[count++ % ring.size()] = symbol;
            matched = advance(matched, symbol.folded);
            if (matched != query_.size()) return;
            size_t start = count - matched;
            hit.line = line;
            hit.column = ring[start % ring.size()].column;
            start -= std::min({start, context, preview - std::min(preview, matched)});
            if (start) hit.preview = "…";
            for (; start < count; ++start) append(ring[start % ring.size()].raw);
        };
        auto consume = [&](unsigned cp) {
            if (cp == '\r' || cp == '\n') {
                flush();
                if (!cr || cp != '\n') ++line;
                cr = cp == '\r';
                columns = {};
                matched = count = 0;
                return true;
            }
            cr = false;
            // The decoder still validates the rest of the file for binary tails.
            if (hit.line && (line != hit.line || shown > preview)) return true;
            auto column = columns.push(cp);
            if (iswspace(cp)) {
                cp = ' ';
                if (pending.raw == ' ') return true;
            }
            // Delay one scalar to mirror search_key's case folding and NFC
            // composition without losing the original grapheme's column.
            hb_codepoint_t composed;
            if (cp >= 128 && pending.column && hb_unicode_compose(unicode, pending.raw, cp, &composed)) {
                pending.raw = composed;
                pending.folded = towlower(composed);
            } else {
                flush();
                pending = {cp, unsigned(towlower(cp)), column};
            }
            return true;
        };
        for (size_t offset = 0; offset < size;) {
            if (cancelled) return ScanResult::Interrupted;
            auto n = pread(fd, decoder.data(), std::min(size - offset, decoder.block_size), offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return ScanResult::Interrupted;
            offset += n;
            if (!decoder.consume(n, offset == size, consume))
                return decoder.may_retry_legacy() ? ScanResult::Legacy : ScanResult::Binary;
        }
        flush();
        return ScanResult::Valid;
    }
};

} // namespace SzpontDesktop
