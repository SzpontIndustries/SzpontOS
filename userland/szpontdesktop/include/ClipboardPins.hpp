#pragma once

#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <atomic>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

struct ClipboardEntry {
    size_t id{}; // Session-local, never serialized.
    std::string text, name{};
    bool operator==(const ClipboardEntry &other) const {
        return name == other.name && text == other.text;
    }
};

struct ClipboardPins {
    using List = std::vector<ClipboardEntry>;
    enum class State { Busy, Ready, Invalid, Full, Failed, Conflict, Unsynced };
    static constexpr size_t max_item = 256 * 1024, max_bytes = 1024 * 1024, max_count = 32;
    static constexpr size_t max_name = 96;
    static bool valid_name(const std::string &name) {
        if (name.size() > max_name || name.find_first_not_of(' ') == name.npos || !SzpontUI::Utf8::valid(name))
            return false;
        for (unsigned char c : name) if (c < 32 || c == 127) return false;
        return true;
    }

    static bool fits(const List &list) {
        size_t bytes = 0;
        for (const auto &entry : list) bytes += entry.text.size();
        return list.size() <= max_count && bytes <= max_bytes;
    }

    std::string directory;
    uid_t uid{geteuid()};
    List base, entries;
    bool saving{};
    std::atomic<bool> done{};
    State result{State::Failed};

    void run() try {
        using namespace SzpontUI;
        if (directory.empty() || getuid() != uid || geteuid() != uid || directory != ProfileIO::profile_directory())
            return;
        auto profile = "clipboard-pins-" + std::to_string(uid);
        if (!saving) {
            ProfileRead status;
            entries = ProfileIO::read_profile<List>(profile, {}, decode, &status);
            if (status == ProfileRead::Loaded || status == ProfileRead::Missing) result = State::Ready;
            return;
        }
        List installed;
        std::string error;
        auto status = ProfileIO::publish_profile(profile, base, installed, decode, [this](FILE *file) {
            auto data = encode(entries);
            return fwrite(data.data(), 1, data.size(), file) == data.size();
        }, error, "Clipboard pins changed");
        if (status == ProfileSave::Conflict) result = State::Conflict;
        else if (installed == entries) {
            if (status == ProfileSave::Saved) result = State::Ready;
            if (status == ProfileSave::PublishedUnsynced) result = State::Unsynced;
        }
    } catch (const std::bad_alloc &) { result = State::Failed; }

private:
    // Little-endian lengths preserve arbitrary multiline UTF-8. The trailing
    // checksum also detects damage that happens to leave valid UTF-8 behind.
    static uint32_t checksum(std::string_view data) {
        uint32_t hash = 2166136261u;
        for (unsigned char byte : data) hash = (hash ^ byte) * 16777619u;
        return hash;
    }

    static std::string encode(const List &list) {
        std::string data = "SZCP1";
        auto put = [&](uint32_t n) {
            for (int i = 0; i < 4; ++i) data += static_cast<char>(n >> (8 * i));
        };
        put(geteuid());
        put(list.size());
        for (const auto &entry : list) {
            put(entry.name.size());
            put(entry.text.size());
            data += entry.name;
            data += entry.text;
        }
        put(checksum(data));
        return data;
    }

    static bool decode(int fd, List &out) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
            (st.st_mode & 0077) || st.st_size < 17 ||
            size_t(st.st_size) > 17 + max_bytes + max_count * (8 + max_name)) return false;
        std::string data(st.st_size, '\0');
        for (size_t pos = 0; pos < data.size();) {
            auto n = read(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        auto get = [&](size_t offset) {
            uint32_t value = 0;
            for (int i = 0; i < 4; ++i) value |= uint32_t(uint8_t(data[offset + i])) << (8 * i);
            return value;
        };
        size_t end = data.size() - 4, pos = 13, count = get(9);
        if (data.compare(0, 5, "SZCP1") || get(5) != geteuid() || count > max_count ||
            get(end) != checksum(std::string_view(data.data(), end))) return false;
        List list;
        while (count--) {
            if (end - pos < 8) return false;
            size_t name = get(pos), text = get(pos + 4);
            pos += 8;
            if (name > max_name || !text || text > max_item || name + text > end - pos) return false;
            ClipboardEntry entry{0, data.substr(pos + name, text), data.substr(pos, name)};
            if (!valid_name(entry.name) || entry.text.find('\0') != entry.text.npos ||
                !SzpontUI::Utf8::valid(entry.text)) return false;
            list.push_back(std::move(entry));
            pos += name + text;
        }
        if (pos != end || !fits(list)) return false;
        out = std::move(list);
        return true;
    }
};

} // namespace SzpontDesktop
