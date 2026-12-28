#pragma once

#include <SzpontSession/SettingsJournal.hpp>
#include "settings_mime_transfer.hpp"
#include "settings_shortcuts_transfer.hpp"
#include "settings_editor_transfer.hpp"
#include "settings_viewer_transfer.hpp"

namespace SettingsPresets {
using SzpontSession::FileSnapshot;
inline constexpr size_t limit = 8192;
inline constexpr size_t named_limit = limit + SettingsTransfer::Mime::limit + SettingsTransfer::Bindings::limit +
                                      1 + SettingsTransfer::Editor::limit + SettingsTransfer::Viewer::limit;
inline bool valid_name(const std::string &name) {
    if (name.empty() || name.size() > 64 || name.front() == '.' || name.front() == ' ' || name.back() == ' ') return false;
    for (unsigned char c : name) if (c < 32 || c == 127 || c == '/') return false;
    return true;
}

// Reference checks need the wire format even if a shell, theme or zone
// named by a saved draft is no longer installed.
inline bool parse_fields(const std::string &bytes, std::vector<std::string> &lines,
                         SettingsTransfer::Mime::Registry::Choices *mime = nullptr,
                         SettingsTransfer::Bindings::Section *shortcuts = nullptr,
                         SettingsTransfer::Editor::Section *editor = nullptr,
                         SettingsTransfer::Viewer::Section *viewer = nullptr) {
    namespace Mime = SettingsTransfer::Mime;
    namespace Bindings = SettingsTransfer::Bindings;
    lines.clear();
    if (mime) mime->clear();
    if (shortcuts) shortcuts->reset();
    if (editor) editor->reset();
    if (viewer) viewer->reset();
    if (bytes.size() > named_limit || bytes.size() < 2 || bytes.back() != '\n') return false;
    size_t payload = bytes.rfind('\n', bytes.size() - 2) + 1;
    if (!payload || bytes.substr(payload) != std::to_string(settings_hash(bytes.data(), payload)) + '\n') return false;
    // Preserve the v1 indices and optional display fields. In v4 the
    // self-delimiting shortcut record precedes an optional MIME record.
    size_t fields_end = payload;
    bool v4 = bytes.rfind("SzpontPreset/4\n", 0) == 0;
    bool v5 = bytes.rfind("SzpontPreset/5\n", 0) == 0;
    if (v5 || v4 || bytes.rfind("SzpontPreset/3\n", 0) == 0) {
        // NUL cannot occur in a text field. Never scan binary preferences for line delimiters.
        fields_end = v5 ? bytes.find('\0') : bytes.rfind(v4 ? Bindings::header : Mime::header, payload);
        if (fields_end >= payload || !fields_end || bytes[fields_end - 1] != '\n') return false;
    }
    if (fields_end + bytes.size() - payload > limit) return false;
    for (size_t p = 0; p < fields_end;) {
        auto end = bytes.find('\n', p);
        if (lines.size() >= 36 || end - p > 1024) return false;
        auto line = bytes.substr(p, end - p);
        for (unsigned char c : line) if (c < 32 || c == 127) return false;
        lines.push_back(std::move(line));
        p = end + 1;
    }
    lines.push_back(bytes.substr(payload, bytes.size() - payload - 1));
    if (fields_end == payload) return (lines.size() == 30 && lines.front() == "SzpontPreset/1") ||
                                      (lines.size() == 37 && lines.front() == "SzpontPreset/2");
    if (lines.size() != 30 && lines.size() != 37) return false;
    auto data = std::string_view(bytes).substr(fields_end, payload - fields_end);
    SettingsTransfer::Editor::Section edit;
    SettingsTransfer::Viewer::Section view;
    if (v5) {
        data.remove_prefix(1);
        if (!SettingsTransfer::Editor::consume(data, edit) || !SettingsTransfer::Viewer::consume(data, view) ||
            (!edit && !view)) return false;
    }
    Bindings::Section keys;
    if ((v4 || (v5 && data.substr(0, Bindings::header.size()) == Bindings::header)) &&
        !Bindings::consume(data, keys)) return false;
    Mime::Registry::Choices choices;
    if (!Mime::decode(data, choices) || Mime::encode(choices) != data) return false;
    if (mime) *mime = std::move(choices);
    if (shortcuts) *shortcuts = std::move(keys);
    if (editor) *editor = std::move(edit);
    if (viewer) *viewer = std::move(view);
    return true;
}

enum class Result { Rejected, Pending, Published, Committed };

class Store {
    int fd = -1;
    std::string root;
    std::string active, committed, trash;

    struct Intent {
        // Empty source means create; empty destination means retire; equal names replace.
        std::string from, to, bytes;
        file_version_t version{};

        std::string encode(const file_version_t &directory) const {
            std::string data = "SZPRE001";
            auto put = [&](uint64_t n) { data.append(reinterpret_cast<const char *>(&n), sizeof(n)); };
            put(geteuid());
            put(version.filesystem); put(version.inode); put(version.generation); put(version.changes);
            // Publication changes the directory counter, but not its identity.
            put(directory.filesystem); put(directory.inode); put(directory.generation);
            data += from + '\n' + to + '\n' + bytes;
            put(settings_hash(data.data(), data.size()));
            return data;
        }

        bool decode(const std::string &data, const file_version_t &directory) {
            constexpr size_t header = 72;
            if (data.size() < header + 10) return false;
            auto field = [&](size_t offset) {
                uint64_t n;
                memcpy(&n, data.data() + offset, sizeof(n));
                return n;
            };
            version = {field(16), field(24), field(32), field(40)};
            auto body = data.substr(header, data.size() - header - 8);
            auto a = body.find('\n');
            if (a == std::string::npos) return false;
            auto b = body.find('\n', a + 1);
            if (b == std::string::npos) return false;
            from = body.substr(0, a);
            to = body.substr(a + 1, b - a - 1);
            bytes = body.substr(b + 1);
            return (!from.empty() || !to.empty()) && (from.empty() || valid_name(from)) && (to.empty() || valid_name(to)) &&
                   bool(version.filesystem) == !from.empty() && bytes.size() <= named_limit && encode(directory) == data;
        }
    };

    static bool capture(const std::string &path, FileSnapshot &file, size_t bound = named_limit) {
        return file.capture(path, bound) && (!file.base.filesystem ||
               (file.original.st_uid == geteuid() && !(file.original.st_mode & 0077) && file.original.st_nlink == 1));
    }

    bool sync() const { return !fsync(fd); }

    // Replay forward only. A durable intent owns neither a changed source nor
    // an occupied destination. Rename preserves the inode and its version.
    Result finish(const Intent &op, const file_version_t &log, bool confirmed) const {
        FileSnapshot src, dst;
        bool deleting = op.to.empty();
        if ((confirmed && !deleting) || (!op.from.empty() && !capture(path(op.from), src)) ||
            !capture(deleting ? trash : path(op.to), dst)) return Result::Pending;
        if (op.from == op.to) {
            // After a crash the new inode may already be visible. Only retry
            // against the original revision, never against a later edit.
            file_version_t published{};
            if (!dst.base.filesystem || (dst.data != op.bytes &&
                !SzpontSession::replace_text(dst.path, op.bytes, 0600, op.version, published))) return Result::Pending;
        } else if (dst.base.filesystem) {
            if (src.base.filesystem || dst.data != op.bytes || (!op.from.empty() && !dst.matches(op.version)))
                return Result::Pending;
        } else if (op.from.empty()) {
            file_version_t published{};
            if (!SzpontSession::replace_text(dst.path, op.bytes, 0600, {}, published)) return Result::Pending;
        } else if (!confirmed) {
            if (!src.base.filesystem || src.data != op.bytes ||
                szpont_publish_file(src.path.c_str(), dst.path.c_str(), RENAME_NOREPLACE, &op.version, nullptr))
                return Result::Pending;
        } else if (src.base.filesystem) return Result::Pending;

        if (!sync()) return Result::Published;
        if (deleting) {
            // A durable commit marker distinguishes an already purged object
            // from a missing source. Never purge before this second barrier.
            if (!confirmed && (szpont_publish_file(active.c_str(), committed.c_str(), RENAME_NOREPLACE, &log, nullptr) ||
                               !sync())) return Result::Published;
            if ((!confirmed || dst.base.filesystem) &&
                (szpont_publish_file(trash.c_str(), nullptr, 0, &op.version, nullptr) || !sync())) return Result::Published;
        }
        if (szpont_publish_file((deleting ? committed : active).c_str(), nullptr, 0, &log, nullptr) || !sync())
            return Result::Published;
        return Result::Committed;
    }

    bool recover(const file_version_t &locked) const {
        FileSnapshot pending, done;
        constexpr size_t log_limit = named_limit + 256;
        if (!capture(active, pending, log_limit) || !capture(committed, done, log_limit) ||
            (pending.base.filesystem && done.base.filesystem)) return false;
        const auto &log = done.base.filesystem ? done : pending;
        Intent op;
        if (log.base.filesystem && (!op.decode(log.data, locked) || !sync() ||
            finish(op, log.base, done.base.filesystem) != Result::Committed))
            return false;
        file_version_t absent{};
        return settings_matches(trash.c_str(), &absent);
    }

    Result publish(const Intent &op, const file_version_t &expected) const {
        file_version_t log{}, absent{};
        if (!current(expected) || !settings_matches((op.to.empty() ? trash : path(op.to)).c_str(),
                op.from == op.to ? &op.version : &absent) ||
            !SzpontSession::replace_text(active, op.encode(expected), 0600, {}, log)) return Result::Rejected;
        if (!sync()) return Result::Pending;
        return finish(op, log, false);
    }

public:
    Store() = default;
    Store(const Store &) = delete;
    Store &operator=(const Store &) = delete;
    ~Store() { if (fd >= 0) close(fd); }

    file_version_t generation{};
    bool current(const file_version_t &expected) const {
        return generation.filesystem && session_same_object(&generation, &expected) &&
               generation.changes == expected.changes && settings_matches(root.c_str(), &expected);
    }

    enum class Collection { Session, Regional };
    bool open(bool create, Collection collection = Collection::Session) {
        const char *home = getenv("HOME");
        if (fd >= 0 || !home || *home != '/' || strlen(home) > 200 || getuid() != geteuid()) return false;
        struct stat st{};
        if (lstat(home, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022)) return false;
        root = (strcmp(home, "/") ? std::string(home) : std::string{}) + "/.config/szpontos/" +
               (collection == Collection::Regional ? "regions" : "presets");
        if (!settings_config_root(home, root.c_str(), create ? SETTINGS_CREATE : SETTINGS_EXISTING)) return false;
        active = root + "/.preset.journal";
        committed = root + "/.preset.committed";
        trash = root + "/.preset.retired";
        fd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        file_version_t locked{};
        return fd >= 0 && !fstat(fd, &st) && st.st_uid == geteuid() && !(st.st_mode & 0077) &&
               !flock(fd, LOCK_EX | LOCK_NB) && !fversion(fd, &locked) && settings_matches(root.c_str(), &locked) &&
               recover(locked) && !fversion(fd, &generation) && current(generation);
    }

    std::string path(const std::string &name) const { return root + "/" + name + ".preset"; }

    bool list(std::vector<std::string> &names, bool allow_prefix = false) const {
        names.clear();
        DIR *dir = opendir(root.c_str());
        if (!dir) return false;
        bool ok = false;
        for (;;) {
            errno = 0;
            auto *item = readdir(dir);
            if (!item) { ok = !errno; break; }
            std::string name(item->d_name);
            if (name.size() <= 7 || name.compare(name.size() - 7, 7, ".preset")) continue;
            name.resize(name.size() - 7);
            if (!valid_name(name)) continue;
            if (names.size() >= 256) { ok = allow_prefix; break; }
            names.push_back(std::move(name));
        }
        std::sort(names.begin(), names.end());
        return !closedir(dir) && ok && current(generation);
    }

    bool read(const std::string &name, FileSnapshot &file) const {
        return valid_name(name) && capture(path(name), file) && file.base.filesystem && current(generation);
    }

    Result create(const std::string &name, const std::string &bytes, const file_version_t &expected) const {
        std::vector<std::string> names;
        if (!valid_name(name) || bytes.size() > named_limit || !list(names) || names.size() >= 256) return Result::Rejected;
        return publish({{}, name, bytes}, expected);
    }

    Result move(const FileSnapshot &source, const std::string &name, bool remove, const file_version_t &expected) const {
        auto from = source.path.substr(source.path.rfind('/') + 1);
        if (from.size() <= 7 || (!remove && !valid_name(name)) || (remove && !name.empty())) return Result::Rejected;
        from.resize(from.size() - 7);
        FileSnapshot fresh;
        if (!read(from, fresh) || fresh.path != source.path || !fresh.matches(source.base) || fresh.data != source.data)
            return Result::Rejected;
        return publish({from, name, fresh.data, fresh.base}, expected);
    }

    Result update(const std::string &name, const FileSnapshot &source, const std::string &bytes,
                  const file_version_t &expected) const {
        FileSnapshot fresh;
        if (bytes.size() > named_limit || !read(name, fresh) || fresh.path != source.path ||
            !fresh.matches(source.base) || fresh.data != source.data) return Result::Rejected;
        return publish({name, name, bytes, fresh.base}, expected);
    }

    bool retains(const std::string &image, const struct stat &object) const {
        std::vector<std::string> names;
        if (!list(names)) return true;
        for (const auto &name : names) {
            FileSnapshot file;
            std::vector<std::string> fields;
            if (!read(name, file) || !parse_fields(file.data, fields)) return true;
            const auto &ref = fields[13];
            if (ref == image) return true;
            if (ref == "auto") continue;
            struct stat other{};
            if (stat(ref.c_str(), &other)) {
                if (errno != ENOENT) return true;
            } else if (other.st_dev == object.st_dev && other.st_ino == object.st_ino) return true;
        }
        return !current(generation);
    }

};
} // namespace SettingsPresets
