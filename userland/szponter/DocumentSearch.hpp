#pragma once

#include "XdgApp.hpp"
#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <cstring>

namespace Szponter {

// Read directly after the retained prefix. For UTF-16 keep the BOM in
// place so each complete span can use the same decoder as SzpontEdit.
class DocumentDecoder {
    char bytes_[16384 + 5];
    size_t retained_{};
    bool first_{true}, wide_{};

public:
    char *data() { return bytes_ + retained_; }
    static constexpr size_t block_size = 16384;

    template<class Emit>
    bool consume(size_t count, bool last, Emit emit) {
        namespace Utf16 = SzpontDesktop::Utf16;
        namespace Utf8 = SzpontUI::Utf8;
        std::string_view bytes(bytes_, retained_ + count);
        if (first_) {
            if (!last && bytes.size() < 3) {
                retained_ = bytes.size();
                return true;
            }
            first_ = false;
            wide_ = Utf16::has_bom(bytes);
            if (bytes.substr(0, 3) == "\xef\xbb\xbf") bytes.remove_prefix(3);
        }

        size_t end = bytes.size();
        if (wide_) {
            if (!last) {
                end -= end % 2;
                if (end > 2) {
                    // A trailing high surrogate needs the next full unit.
                    unsigned char high = bytes[end - (bytes[0] == '\xff' ? 1 : 2)];
                    if (high >= 0xd8 && high <= 0xdb) end -= 2;
                }
            }
            if (!Utf16::read_text(bytes.substr(0, end), end, emit)) return false;
        } else {
            if (!last) end = Utf8::previous(bytes, end);
            auto chunk = bytes.substr(0, end);
            if (bytes.size() - end > 4 || !Utf8::valid(chunk)) return false;
            for (size_t i = 0; i < end;) {
                auto cp = SzpontUI::StringUtils::decode_utf8(chunk, i);
                if (!Utf16::text_scalar(cp) || !emit(cp)) return false;
            }
        }
        size_t prefix = wide_ ? 2 : 0;
        memmove(bytes_ + prefix, bytes.data() + end, bytes.size() - end);
        retained_ = prefix + bytes.size() - end;
        return true;
    }
};

// TextArea::at_column counts graphemes, with tab stops every four columns.
class EditorColumn {
    unsigned previous_{};
    size_t start_{}, next_{};

    bool boundary(unsigned cp) const {
        if (previous_ < 128 && cp < 128) return true;
        auto pair = SzpontUI::Utf8::encode(previous_);
        size_t split = pair.size();
        pair += SzpontUI::Utf8::encode(cp);
        return SzpontUI::Utf8::grapheme_boundary(pair, split);
    }

public:
    size_t push(unsigned cp) {
        if (boundary(cp)) {
            start_ = next_;
            next_ += cp == '\t' ? 4 - next_ % 4 : 1;
        }
        previous_ = cp;
        return start_ + 1;
    }
};

} // namespace Szponter
