#pragma once

#include "../../../szpontdesktop/include/LegacyText.hpp"
#include "../../../szpontdesktop/include/XdgApp.hpp"
#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/TextLimits.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <atomic>
#include <cerrno>

namespace SzpontTerminal {

struct ExportFormat {
    // Stable journal values, independent of the editor's UI preferences.
    enum Encoding : unsigned char { Utf8, Utf8Bom, Utf16LE, Utf16BE, Windows1250, Iso88592 };
    enum Ending : unsigned char { LF, CRLF, CR };
    Encoding encoding{Utf8};
    Ending ending{LF};

    bool valid() const { return encoding <= Iso88592 && ending <= CR; }
    const char *name() const {
        static constexpr const char *names[]{"UTF-8", "UTF-8 BOM", "UTF-16LE", "UTF-16BE", "Windows-1250", "ISO-8859-2"};
        return names[encoding];
    }
    const char *lines() const { return ending == LF ? "LF" : ending == CRLF ? "CRLF" : "CR"; }
    std::string label() const { return std::string(name()) + " · " + lines(); }

    // Commit the conversion only on success: retry must see the same UTF-8 snapshot.
    int convert(std::string &text, unsigned &unsupported, const std::atomic<bool> &cancelled,
                bool fragment = false) const {
        namespace Legacy = SzpontDesktop::LegacyText;
        if (!valid() || !SzpontUI::Utf8::valid(text)) return EINVAL;
        unsupported = 0;
        if (!fragment && encoding == Utf8 && text.compare(0, 3, "\xef\xbb\xbf") == 0) {
            unsupported = 0xfeff; // Otherwise the reader would consume content as a BOM.
            return EILSEQ;
        }
        const auto *page = encoding == Windows1250 ? &Legacy::windows1250 :
                           encoding == Iso88592 ? &Legacy::iso88592 : nullptr;
        const bool wide = encoding == Utf16LE || encoding == Utf16BE;
        std::string bytes;
        bytes.reserve(text.size());
        auto unit = [&](unsigned u) {
            bytes += char(encoding == Utf16LE ? u : u >> 8);
            bytes += char(encoding == Utf16LE ? u >> 8 : u);
        };
        auto separator = [&](char c) {
            if (wide) unit(c);
            else bytes += c;
        };
        if (!fragment && wide) unit(0xfeff);
        if (!fragment && encoding == Utf8Bom) bytes += "\xef\xbb\xbf";
        for (size_t i = 0; i < text.size();) {
            if (cancelled) return ECANCELED;
            size_t start = i;
            unsigned c = SzpontUI::StringUtils::decode_utf8(text, i);
            if (c == '\r' || c == '\n') {
                if (c == '\r' && i < text.size() && text[i] == '\n') ++i;
                if (ending != LF) separator('\r');
                if (ending != CR) separator('\n');
            } else if (page) {
                auto byte = page->encode(c);
                if (!byte) { unsupported = c; return EILSEQ; }
                bytes += char(byte);
            } else if (wide) {
                if (!SzpontDesktop::Utf16::text_scalar(c)) { unsupported = c; return EILSEQ; }
                if (c < 0x10000) unit(c);
                else {
                    c -= 0x10000;
                    unit(0xd800 + (c >> 10));
                    unit(0xdc00 + (c & 1023));
                }
            } else bytes.append(text, start, i - start);
            if (bytes.size() > SzpontUI::max_text_bytes) return EFBIG;
        }
        text.swap(bytes);
        return 0;
    }
};

} // namespace SzpontTerminal
