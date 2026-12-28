#pragma once

#include "ExportEncoding.hpp"

namespace SzpontTerminal {

struct AppendDocument {
    bool ambiguous{}, separator{};

    // Inspect scalars only for validation and line boundaries. Never round-trip
    // the prefix: mixed line endings and even a BOM-only file must survive.
    int inspect(std::string_view raw, ExportFormat &format, bool alternate,
                const std::atomic<bool> &cancelled) {
        namespace Legacy = SzpontDesktop::LegacyText;
        namespace Wide = SzpontDesktop::Utf16;
        using F = ExportFormat;
        format = {};
        ambiguous = separator = false;
        unsigned last = 0;
        bool found = false;
        auto observe = [&](unsigned c) {
            if (cancelled || !Wide::text_scalar(c)) return false;
            if (!found && (last == '\r' || c == '\n')) {
                format.ending = last != '\r' ? F::LF : c == '\n' ? F::CRLF : F::CR;
                found = true;
            }
            last = c;
            return true;
        };
        if (Wide::has_bom(raw)) {
            format.encoding = raw.front() == '\xff' ? F::Utf16LE : F::Utf16BE;
            if (!Wide::read_text(raw, raw.size(), observe)) return cancelled ? ECANCELED : EINVAL;
        } else if (raw.substr(0, 3) == "\xef\xbb\xbf" || SzpontUI::Utf8::valid(raw)) {
            if (raw.substr(0, 3) == "\xef\xbb\xbf") {
                format.encoding = F::Utf8Bom;
                raw.remove_prefix(3);
                if (!SzpontUI::Utf8::valid(raw)) return EINVAL;
            }
            for (size_t i = 0; i < raw.size();)
                if (!observe(SzpontUI::StringUtils::decode_utf8(raw, i))) return cancelled ? ECANCELED : EINVAL;
        } else {
            constexpr std::u32string_view polish = U"ĄĆĘŁŃÓŚŹŻąćęłńóśźż";
            int score = 0;
            ambiguous = true;
            for (unsigned char b : raw) {
                auto w = Legacy::windows1250.decode(b), l = Legacy::iso88592.decode(b);
                if (!observe(w)) return cancelled ? ECANCELED : EINVAL;
                if (!l) ambiguous = false;
                if (w != l) score += (polish.find(w) != polish.npos) - (polish.find(l) != polish.npos);
            }
            format.encoding = ambiguous && ((score < 0) != alternate) ? F::Iso88592 : F::Windows1250;
        }
        if (!found && last == '\r') format.ending = F::CR;
        separator = last && last != '\r' && last != '\n';
        return 0;
    }

    int prepare(std::string &bytes, const std::string &snapshot, ExportFormat &format,
                bool alternate, unsigned &unsupported, const std::atomic<bool> &cancelled) {
        if (int rc = inspect(bytes, format, alternate, cancelled)) return rc;
        std::string suffix = separator ? "\n" + snapshot : snapshot;
        if (int rc = format.convert(suffix, unsupported, cancelled, !bytes.empty())) return rc;
        if (bytes.size() > SzpontUI::max_text_bytes - suffix.size()) return EFBIG;
        bytes += suffix;
        return 0;
    }
};

} // namespace SzpontTerminal
