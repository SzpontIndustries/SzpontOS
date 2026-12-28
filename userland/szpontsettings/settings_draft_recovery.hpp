#pragma once

#include "settings_presets.hpp"
#include <map>

namespace SettingsDraft {
struct Edit {
    std::string base, value, context;
};
using Edits = std::map<std::string, Edit>;

inline constexpr const char *imports[] = {"import/1:bookmarks", "import/1:snippets", "import/1:launcher",
                                         "import/1:files", "import/1:terminal"};
inline size_t context_limit(const std::string &key) {
    for (auto id : imports) if (key == id) return 64 * 1024;
    return 8192;
}

// Import contexts contain decisions indexed by the verified backup's row order.
// Never put clipboard text or entire catalogs into the recovery slot.
struct Recipe {
    std::string bytes;
    void number(uint64_t n) { bytes.append(reinterpret_cast<const char *>(&n), sizeof n); }
    void text(const std::string &s) { number(s.size()); bytes += s; }
    void version(const file_version_t &v) {
        number(v.filesystem); number(v.inode); number(v.generation); number(v.changes);
    }
    void folder(const std::string &path, const file_version_t &id) { text(path); version(id); }
};

struct Reader {
    std::string_view bytes;
    bool valid{true};
    uint64_t number() {
        uint64_t n{};
        if (bytes.size() < sizeof n) { valid = false; return 0; }
        memcpy(&n, bytes.data(), sizeof n);
        bytes.remove_prefix(sizeof n);
        return n;
    }
    bool flag() {
        auto n = number();
        if (n > 1) valid = false;
        return n == 1;
    }
    std::string text(size_t limit = 255) {
        auto n = number();
        if (n > limit || n > bytes.size() || bytes.substr(0, n).find('\0') != bytes.npos) {
            valid = false;
            return {};
        }
        std::string result(bytes.substr(0, n));
        bytes.remove_prefix(n);
        return result;
    }
    file_version_t version() { return {number(), number(), number(), number()}; }
    bool matches(const file_version_t &now) {
        auto saved = version();
        return valid && session_same_version(&saved, &now);
    }
    bool parent(const file_version_t &now) {
        auto saved = version();
        return valid && (!saved.filesystem || session_same_object(&saved, &now));
    }
    bool done() const { return valid && bytes.empty(); }
};

// Keep the store envelope compatible with older drafts. Action IDs are
// stable across desktop releases; array positions and translated labels aren't.
inline constexpr char shortcut_prefix[] = "shortcut/1:";
inline std::string shortcut_key(const char *action) { return std::string(shortcut_prefix) + action; }

// The preset schema supplies the field order and all typed value checks. Only
// reconstruct a full preset in memory, overlaying edits on today's account.
inline std::string preset(const std::vector<SettingsPresets::Field> &fields) {
    std::string bytes = "SzpontPreset/1\n";
    for (const auto &field : fields) bytes += field.value + '\n';
    return bytes + std::to_string(settings_hash(bytes.data(), bytes.size())) + '\n';
}

class Store {
    static constexpr size_t limit = 256 * 1024;
    std::string root, path, previous;
    file_version_t version{};
    int lock{-1};
    bool unsynced{}, damaged{};
    file_version_t directory{}, lease{};

    static bool private_file(const struct stat &st) {
        return S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 0077) && st.st_nlink == 1;
    }

    bool safe(settings_root_mode mode) const {
        struct stat st{};
        const char *home = getenv("HOME");
        return home && *home == '/' && getuid() == geteuid() && !lstat(home, &st) && S_ISDIR(st.st_mode) &&
               st.st_uid == geteuid() && !(st.st_mode & 0022) &&
               settings_config_root(home, root.c_str(), mode) && !lstat(root.c_str(), &st) && !(st.st_mode & 0077);
    }

    static std::string header() { return "SzpontDraft/1\n" + std::to_string(geteuid()) + "\n"; }

    static bool decode(const std::string &bytes, Edits &out) {
        auto prefix = header();
        if (bytes.size() <= prefix.size() + 8 || bytes.compare(0, prefix.size(), prefix)) return false;
        size_t pos = prefix.size(), end = bytes.size() - 8;
        uint64_t hash;
        memcpy(&hash, bytes.data() + end, sizeof hash);
        if (hash != settings_hash(bytes.data(), end)) return false;
        auto get = [&](std::string &text, size_t maximum = 8192) {
            uint32_t length;
            if (end - pos < sizeof length) return false;
            memcpy(&length, bytes.data() + pos, sizeof length);
            pos += sizeof length;
            if (length > end - pos || length > maximum) return false;
            text.assign(bytes, pos, length);
            pos += length;
            return true;
        };
        Edits decoded;
        while (pos < end) {
            std::string key;
            Edit e;
            if (decoded.size() >= 512 || !get(key) || key.empty() || key.size() > 256 || key.find('\0') != key.npos ||
                !get(e.base) || !get(e.value) || !get(e.context, context_limit(key)) ||
                (key != "viewer" && (e.value.find('\0') != key.npos || e.base.find('\0') != key.npos)) ||
                !decoded.emplace(key, std::move(e)).second) return false;
        }
        out = std::move(decoded);
        return true;
    }

public:
    Store() = default;
    Store(const Store &) = delete;
    Store &operator=(const Store &) = delete;
    ~Store() { if (lock >= 0) close(lock); }

    bool pending() const { return version.filesystem || unsynced; }
    bool damaged_slot() const { return damaged; }
    bool current() const {
        file_version_t now{};
        return lock >= 0 && safe(SETTINGS_EXISTING) && !szpont_lversion(root.c_str(), &now) && session_same_object(&directory, &now) &&
               settings_matches((path + ".lock").c_str(), &lease) &&
               settings_matches(path.c_str(), &version);
    }

    // Prefer abandoned slots over empty ones. The lock survives atomic file
    // replacement, but is released by the OS even if the editor crashes.
    bool open(Edits &out, bool fresh = false) {
        if (lock >= 0) return false;
        auto home = getenv("HOME");
        if (!home || strlen(home) > 200) return false;
        root = (strcmp(home, "/") ? std::string(home) : std::string{}) + "/.config/szpontos/drafts";
        if (!safe(SETTINGS_CREATE) || szpont_lversion(root.c_str(), &directory)) return false;
        for (bool occupied : {true, false}) for (int i = 0; i < 16; ++i) {
            if (fresh && occupied) continue;
            auto slot = root + "/" + std::to_string(i);
            struct stat st{};
            if ((!lstat(slot.c_str(), &st)) != occupied) continue;
            int fd = ::open((slot + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
            if (fd < 0) continue;
            SzpontSession::FileSnapshot file;
            if (fstat(fd, &st) || !private_file(st) || flock(fd, LOCK_EX | LOCK_NB) ||
                fversion(fd, &lease) || !settings_matches((slot + ".lock").c_str(), &lease)) {
                close(fd);
                continue;
            }
            // Recheck occupancy under the lease. Never adopt another editor's
            // abandoned work while retrying a failed first write.
            if (!file.capture(slot, limit) || bool(file.base.filesystem) != occupied ||
                (occupied && (!private_file(file.original) || !decode(file.data, out)))) {
                damaged |= occupied;
                close(fd);
                continue;
            }
            lock = fd;
            path = slot;
            version = file.base;
            previous = std::move(file.data);
            return true;
        }
        return false;
    }

    // A visible commit without a durability acknowledgement still needs its
    // original recovery point. Future edits must use another generation.
    void preserve() {
        if (lock >= 0) close(lock);
        lock = -1;
        version = {};
        previous.clear();
        unsynced = false;
    }

    bool save(const Edits &edits) {
        if (edits.size() > 512) return false;
        if (lock < 0) {
            Edits unused;
            if (edits.empty()) return true;
            if (!open(unused, true)) return false;
        }
        std::string bytes;
        if (!edits.empty()) {
            bytes = header();
            for (const auto &[key, e] : edits) {
                if (key.empty() || key.size() > 256) return false;
                for (auto text : {&key, &e.base, &e.value, &e.context}) {
                    if (text->size() > (text == &e.context ? context_limit(key) : 8192)) return false;
                    uint32_t n = text->size();
                    bytes.append(reinterpret_cast<const char *>(&n), sizeof n);
                    bytes += *text;
                }
                if (bytes.size() > limit - 8) return false;
            }
            uint64_t hash = settings_hash(bytes.data(), bytes.size());
            bytes.append(reinterpret_cast<const char *>(&hash), sizeof hash);
        }
        if (!current()) return false;
        if (bytes != previous || (bytes.empty() && version.filesystem)) {
            if (bytes.empty()) {
                if (szpont_publish_file(path.c_str(), nullptr, 0, &version, nullptr)) return false;
                version = {};
            } else if (!settings_replace_in(path.c_str(), bytes.data(), bytes.size(), 0600, &version, &version,
                                             nullptr, nullptr, &directory)) return false;
            previous = std::move(bytes);
            unsynced = true;
        }
        if (unsynced && !settings_sync(path.c_str())) return false;
        unsynced = false;
        return true;
    }
};

struct Write {
    struct Result { uint64_t id{}; bool ok{}; };
    uint64_t id{};
    Store *store{};
    Edits edits;

    Result run() const { return {id, store->save(edits)}; }
};
} // namespace SettingsDraft
