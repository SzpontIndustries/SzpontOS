#pragma once

#include "PinnedDocumentRelocation.hpp"
#include <SzpontUI/Widgets/Controls.hpp>
#include <cstring>
#include <fcntl.h>

namespace SzpontDesktop {

// The lock spans the staging checkpoint, guarded rename and directory barrier.
// A second session must also hold the exact revision it originally loaded.
struct PinnedDocumentExportRecovery {
    using Journal = SzpontUI::ProfileIO::ProfileFile;
    using Read = SzpontUI::ProfileRead;
    using Target = SzpontUI::FilePicker::SaveTarget;
    PinnedDocuments profile;
    std::vector<PinnedDocumentRelocation::Row> rows;
    std::string base, bytes;
    Target target;
    file_version_t base_version{}, profile_version{}, staged{};
    unsigned long nonce{};
    bool published{}, failed{}, durable{};

    bool current_account() const {
        return owner == getuid() && owner == geteuid() && dir == SzpontUI::ProfileIO::profile_directory();
    }

    std::string name() const { return "launcher-pin-export-" + std::to_string(owner); }
    std::string pins_path() const { return dir + "/launcher-pins-" + std::to_string(owner) + ".conf"; }
    std::string temporary() const {
        return target.path.substr(0, target.path.rfind('/') + 1) + ".sz-pins-" + std::to_string(nonce);
    }
    static bool matches(const std::string &path, const file_version_t &expected) {
        file_version_t now{};
        return !szpont_lversion(path.c_str(), &now) && DocumentLaunch::same_object(now, expected) &&
               now.changes == expected.changes;
    }
    bool reserved(const Target &dest) const {
        auto path = dir + '/' + name() + ".conf";
        return dest.path == path || dest.path == pins_path() ||
               dest.path == dir + "/." + name() + ".lock" ||
               dest.path == dir + "/.launcher-pins-" + std::to_string(owner) + ".lock" ||
               (dest.version && (DocumentLaunch::same_object(*dest.version, revision) ||
                                 DocumentLaunch::same_object(*dest.version, profile_version)));
    }

    Read load() {
        if (!attached()) return Read::Unreadable;
        Journal file(name());
        auto state = file.open_locked(false);
        if (state != Read::Loaded) return state;
        state = file.snapshot([&](int fd, const std::string &) {
            struct stat st{};
            if (!private_file(fd, st) || fversion(fd, &revision) || st.st_size < 8 || st.st_size > 131072) return false;
            std::string data(st.st_size, '\0');
            for (size_t pos = 0; pos < data.size();) {
                auto n = read(fd, data.data() + pos, data.size() - pos);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return false;
                pos += n;
            }
            return decode(data);
        });
        durable = state == Read::Loaded;
        return state;
    }

    bool lock(Journal &file) const {
        return attached() && file.open_locked(true) == Read::Loaded && current(file);
    }

    bool store(Journal &file) {
        durable = false;
        if (!current(file) || rows.size() != profile.entries.size() || rows.empty()) return false;
        std::string data;
        auto put = [&](const auto &v) { data.append(reinterpret_cast<const char *>(&v), sizeof(v)); };
        auto text = [&](const std::string &s) { put(s.size()); data += s; };
        put(format); put(owner); put(profile_version); put(base_version); text(base);
        text(target.path); put(target.parent); put(target.version.value_or(file_version_t{}));
        put(nonce); put(staged); put(published ? 2U : failed ? 1U : 0U); text(bytes); put(rows.size());
        for (size_t i = 0; i < rows.size(); ++i) {
            const auto &entry = profile.entries[i];
            text(entry.label); text(entry.file.path); put(entry.file.version); put(entry.file.parent);
            put(unsigned(entry.folder) | (unsigned(rows[i].selected) << 1));
        }
        put(DocumentLaunch::checksum(14695981039346656037UL, data));
        file_version_t next{};
        std::string error;
        auto status = file.publish([&](FILE *fp) { return fwrite(data.data(), 1, data.size(), fp) == data.size(); },
            [&](const std::string &, int fd) {
                struct stat st{};
                return attached() && private_file(fd, st) && !fversion(fd, &next);
            }, error);
        durable = status == SzpontUI::ProfileSave::Saved;
        if (durable || status == SzpontUI::ProfileSave::PublishedUnsynced) revision = next;
        return durable;
    }

    bool erase(Journal &file) {
        if (!current(file)) return false;
        auto path = dir + '/' + name() + ".conf";
        int fd = open(dir.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return false;
        if (revision.filesystem && !szpont_publish_file(path.c_str(), nullptr, 0, &revision, nullptr)) revision = {};
        bool ok = !revision.filesystem && !fsync(fd);
        return !close(fd) && ok;
    }

private:
    static constexpr unsigned long format = 0x535a50494e530001UL;
    uid_t owner{geteuid()};
    std::string dir{SzpontUI::ProfileIO::profile_directory()};
    file_version_t revision{};

    bool attached() const {
        const char *home = getenv("HOME");
        if (!home || *home != '/' || !current_account() || dir.find(std::string(home) + '/') ||
            (dir + '/').find("/../") != dir.npos) return false;
        for (size_t end = strlen(home);; end = dir.find('/', end + 1)) {
            struct stat st{};
            if (lstat(dir.substr(0, end).c_str(), &st)) return errno == ENOENT && end != strlen(home);
            if (!S_ISDIR(st.st_mode) || st.st_uid != owner || (st.st_mode & 0022)) return false;
            if (end == dir.npos) return true;
        }
    }
    bool private_file(int fd, struct stat &st) const {
        return !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == owner && st.st_nlink == 1 && !(st.st_mode & 0077);
    }
    bool current(Journal &file) const {
        if (!attached()) return false;
        auto state = file.snapshot([&](int fd, const std::string &) {
            struct stat st{};
            file_version_t v{};
            return private_file(fd, st) && !fversion(fd, &v) && DocumentLaunch::same_object(v, revision) &&
                   v.changes == revision.changes;
        });
        return state == (revision.filesystem ? Read::Loaded : Read::Missing);
    }
    bool decode(std::string_view data) {
        unsigned long sum{}, tag{};
        memcpy(&sum, data.data() + data.size() - sizeof(sum), sizeof(sum));
        data.remove_suffix(sizeof(sum));
        if (sum != DocumentLaunch::checksum(14695981039346656037UL, data)) return false;
        auto get = [&](auto &v) {
            if (data.size() < sizeof(v)) return false;
            memcpy(&v, data.data(), sizeof(v));
            data.remove_prefix(sizeof(v));
            return true;
        };
        auto text = [&](std::string &s) {
            size_t n{};
            if (!get(n) || n > data.size()) return false;
            s = data.substr(0, n);
            data.remove_prefix(n);
            return true;
        };
        uid_t uid{};
        size_t count{};
        unsigned phase{};
        file_version_t previous{};
        if (!get(tag) || tag != format || !get(uid) || uid != owner || !get(profile_version) ||
            !get(base_version) || !text(base) || (!base.empty() && !PinnedDocuments::valid_base(base)) ||
            bool(base_version.filesystem) != !base.empty() || !text(target.path) || !get(target.parent) ||
            !get(previous) || !get(nonce) || !get(staged) || !get(phase) || phase > 2 || !text(bytes) ||
            !get(count) || !count || count > PinnedDocuments::limit) return false;
        if (previous.filesystem) target.version = previous;
        published = phase == 2;
        failed = phase == 1;
        if ((published && !staged.filesystem) || (staged.filesystem && temporary() == target.path)) return false;
        if (target.path.empty()) {
            if (target.parent.filesystem || target.version || staged.filesystem) return false;
        } else if (!target.parent.filesystem || target.path == "/" || !PinnedDocuments::valid_base(target.path) ||
                   reserved(target)) return false;
        std::string expected;
        for (size_t i = 0; i < count; ++i) {
            auto &e = profile.entries.emplace_back();
            unsigned flags{};
            if (!text(e.label) || !PinnedDocuments::valid_label(e.label) || !text(e.file.path) ||
                e.file.path == "/" || !PinnedDocuments::valid_base(e.file.path) || !get(e.file.version) ||
                !e.file.version.filesystem || !get(e.file.parent) || !e.file.parent.filesystem ||
                !get(flags) || flags > 3) return false;
            e.folder = flags & 1;
            auto &row = rows.emplace_back();
            row.selected = flags & 2;
            row.path = e.file.path;
            if (!base.empty() && row.path != base && PinnedDocumentRelocation::under(row.path, base))
                row.path.erase(0, base == "/" ? 1 : base.size() + 1);
            if (row.selected) expected.append(row.path).push_back('\0');
        }
        return data.empty() && (bytes.empty() ? !staged.filesystem : bytes == expected);
    }
};

} // namespace SzpontDesktop
