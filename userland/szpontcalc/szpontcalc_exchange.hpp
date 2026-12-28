#pragma once

#include "szpontcalc_document.hpp"
#include <SzpontUI/Theme/ProfileIO.hpp>

namespace CalcDocument::Exchange {
enum Slot : size_t { TextIn, TsvIn, CsvIn, TextOut, CsvOut, Count };
struct Format {
    TextEncoding encoding{};
    bool bom{};
    char column{}, point{};

    bool valid(size_t slot) const {
        if (slot >= Count || unsigned(encoding) > unsigned(TextEncoding::Iso88592) ||
            (slot >= TextOut && encoding == TextEncoding::Auto) ||
            (bom && (slot < TextOut || encoding != TextEncoding::Utf8))) return false;
        if (slot == CsvIn || slot == CsvOut)
            return (column == ',' || column == ';') && (point == ',' || point == '.');
        return !column && (slot == TsvIn ? point == ',' || point == '.' : !point);
    }
    bool operator==(const Format &f) const {
        return encoding == f.encoding && bom == f.bom && column == f.column && point == f.point;
    }
};
using Profiles = std::array<std::optional<Format>, Count>;
inline constexpr size_t length = 8 + Count * 5;

// Fixed slots distinguish an unset preference from automatic decoding.
inline std::string encode(const Profiles &profiles) {
    std::string bytes = "SZCFMT01";
    for (size_t i = 0; i < Count; ++i) {
        if (!profiles[i]) { bytes.append(5, '\0'); continue; }
        const auto &f = *profiles[i];
        if (!f.valid(i)) return {};
        bytes += char(1);
        bytes += char(f.encoding);
        bytes += char(f.bom);
        bytes += f.column;
        bytes += f.point;
    }
    return bytes;
}

inline bool decode(std::string_view bytes, Profiles &out) {
    if (bytes.size() != length || bytes.substr(0, 8) != "SZCFMT01") return false;
    Profiles profiles{};
    for (size_t i = 0; i < Count; ++i) {
        auto p = bytes.data() + 8 + i * 5;
        if (p[0]) profiles[i] = Format{TextEncoding(p[1]), bool(p[2]), p[3], p[4]};
    }
    if (encode(profiles) != bytes) return false;
    out = profiles;
    return true;
}

inline std::string name() { return "calc-exchange-" + std::to_string(geteuid()); }
inline bool attached() {
    const char *home = getenv("HOME");
    auto root = SzpontUI::ProfileIO::profile_directory();
    if (!home || *home != '/' || getuid() != geteuid() || root.find(std::string(home) + '/') != 0 ||
        root.find("/../") != root.npos || root.find("/./") != root.npos || root.find("//") != root.npos) return false;
    for (size_t end = strlen(home);; end = root.find('/', end + 1)) {
        struct stat st{};
        if (lstat(root.substr(0, end).c_str(), &st)) return end > strlen(home) && errno == ENOENT;
        if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022)) return false;
        if (end == root.npos) return true;
    }
}
inline bool load(int fd, Profiles &profiles) {
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size != length || st.st_uid != geteuid() ||
        st.st_nlink != 1 || (st.st_mode & 0077)) return false;
    std::string bytes(length, '\0');
    for (size_t offset = 0; offset < length;) {
        auto n = read(fd, bytes.data() + offset, length - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        offset += n;
    }
    return decode(bytes, profiles);
}
inline bool capture(Profiles &profiles) {
    if (!attached()) return false;
    SzpontUI::ProfileRead status;
    profiles = SzpontUI::ProfileIO::read_profile<Profiles>(name(), {}, load, &status);
    return status == SzpontUI::ProfileRead::Loaded || status == SzpontUI::ProfileRead::Missing;
}

template<class Edit>
SzpontUI::ProfileSave update(Edit edit, const SzpontUI::BeforePublish &before = {}) {
    using namespace SzpontUI;
    if (!attached()) return ProfileSave::Failed;
    Profiles published{};
    std::string data, error;
    return ProfileIO::update_profile(name(), published, load, [&](Profiles current) {
        if (!attached() || !edit(current)) return ProfileSave::Conflict;
        data = encode(current);
        return data.empty() ? ProfileSave::Failed : ProfileSave::Saved;
    }, [&](FILE *out) { return fwrite(data.data(), 1, data.size(), out) == data.size(); }, error, before);
}
} // namespace CalcDocument::Exchange
