#pragma once

#include "XdgApp.hpp"
#include "LegacyText.hpp"
#include "SearchFilters.hpp"
#include "../lib/libszpontui/src/Widgets/PickerTimeZone.hpp"
#include <SzpontUI/Theme/Theme.hpp>
#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <cstring>
#include <map>
#include <wchar.h>

namespace Szponter {

// Load the account's TZif once on the traversal worker. Compare civil days
// rather than subtracting 86400 seconds across a clock change.
struct DocumentCriteria {
    SearchFilters::Bounds bounds;
    std::shared_ptr<const SzpontUI::PickerTimeZone> zone;
    std::string timezone;
    int today{};

    int local_day(time_t stamp) const {
        auto wall = zone->format(stamp);
        return SearchFilters::day(std::string_view(wall).substr(0, 10));
    }
    bool prepare(const SearchFilters &filters) {
        if (!filters.modified.empty()) {
            timezone = SzpontUI::ThemeManager::instance().region()->timezone;
            zone = SzpontUI::PickerTimeZone::load(timezone);
            if (!zone || !(today = local_day(time(nullptr)))) return false;
        }
        return filters.resolve(today, bounds);
    }
    bool current() const {
        return !zone || (timezone == SzpontUI::ThemeManager::instance().region()->timezone &&
                         today == local_day(time(nullptr)));
    }
    bool matches(uint64_t size, time_t modified) const {
        if (size < bounds.low || size > bounds.high) return false;
        if (!zone) return true;
        int date = local_day(modified);
        return date && date >= bounds.first && date <= bounds.last;
    }
};

// Key by decoded match offset, not display coordinates: two matches can
// start in the same grapheme. Revisiting a page keeps the same keys.
struct EditorPosition { size_t line, column, nano_column; std::string encoding; };
using MarkedOccurrences = std::map<size_t, EditorPosition>;

// Read directly after the retained prefix. For UTF-16 keep the BOM in
// place so each complete span can use the same decoder as SzpontEdit.
class DocumentDecoder {
    char bytes_[16384 + 5];
    size_t retained_{};
    bool first_{true}, wide_{}, bom_{}, invalid_utf8_{};
    const SzpontDesktop::LegacyText::CodePage *page_{};
    std::string_view requested_;
    size_t sampled_{}, other_{};
    bool polish_{}, ascii_prefix_{};

    template<class Emit>
    bool legacy(std::string_view bytes, bool last, Emit emit) {
        // Apply the XDG Polish evidence test independently to each page.
        // An ASCII prefix can fill the entire MIME probe; keep looking for
        // evidence in that case. Always validate every byte through EOF.
        constexpr std::u32string_view letters = U"ĄĆĘŁŃÓŚŹŻąćęłńóśźż";
        for (unsigned char byte : bytes) {
            auto cp = page_->decode(byte);
            if (!cp) return false;
            if (sampled_ < 4096 || ascii_prefix_) {
                ++sampled_;
                if (cp >= 128) {
                    if (letters.find(cp) != letters.npos) polish_ = true;
                    else ++other_;
                }
                if (sampled_ == 4096) ascii_prefix_ = !polish_ && !other_;
            }
            if (!emit(cp)) return false;
        }
        return !requested_.empty() || !last || (polish_ && other_ * 2 < sampled_);
    }

public:
    explicit DocumentDecoder(const SzpontDesktop::LegacyText::CodePage *page = nullptr, std::string_view requested = {})
        : page_(page), requested_(requested) {}
    const char *encoding() const {
        if (page_) return page_ == &SzpontDesktop::LegacyText::windows1250 ? "Windows-1250" : "ISO-8859-2";
        return !wide_ ? "UTF-8" : bytes_[0] == '\xff' ? "UTF-16LE" : "UTF-16BE";
    }
    bool may_retry_legacy() const { return invalid_utf8_ && !bom_; }
    bool utf8() const { return !page_ && !wide_; }
    bool utf8_bom() const { return utf8() && bom_; }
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
            bom_ = wide_ || bytes.substr(0, 3) == "\xef\xbb\xbf";
            if (page_ && bom_) {
                if (requested_.empty()) return false;
                wide_ = bom_ = false; // An explicit single-byte interpretation reads every byte.
            }
            if (!bom_ && (requested_ == "UTF-16LE" || requested_ == "UTF-16BE")) {
                memmove(bytes_ + 2, bytes.data(), bytes.size());
                bool little = requested_ == "UTF-16LE";
                bytes_[0] = little ? '\xff' : '\xfe';
                bytes_[1] = little ? '\xfe' : '\xff';
                bytes = {bytes_, bytes.size() + 2};
                wide_ = true;
            }
            if (!requested_.empty() && requested_ != encoding()) return false;
            if (!wide_ && bom_) bytes.remove_prefix(3);
        }
        if (page_) {
            retained_ = 0;
            return legacy(bytes, last, emit);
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
            if (bytes.size() - end > 4 || !Utf8::valid(chunk)) {
                invalid_utf8_ = true;
                return false;
            }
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
    size_t end_column() const { return next_ + 1; }
    size_t push(unsigned cp) {
        if (boundary(cp)) {
            start_ = next_;
            next_ += cp == '\t' ? 4 - next_ % 4 : 1;
        }
        previous_ = cp;
        return start_ + 1;
    }
};

// nano's actual_x() walks display cells with advance_over(), not graphemes.
// The system nanorc uses nano's default eight-cell tab stops.
class NanoColumn {
    size_t next_{};
public:
    size_t end_column() const { return next_ + 1; }
    size_t push(unsigned cp) {
        size_t start = next_;
        if (cp == '\t') next_ += 8 - next_ % 8;
        else if (cp < 32 || (cp >= 127 && cp < 160)) next_ += 2;
        else if (cp < 128) ++next_;
        else {
            int width = wcwidth(static_cast<wchar_t>(cp));
            next_ += width < 0 ? 1 : width;
        }
        return start + 1;
    }
};

} // namespace Szponter
