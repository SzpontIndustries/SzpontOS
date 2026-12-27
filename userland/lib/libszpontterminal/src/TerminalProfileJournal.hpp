#pragma once

#include <SzpontTerminal/TerminalProfile.hpp>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontTerminal {
namespace {
using SzpontUI::ProfileRead;
bool same_object(const file_version_t &, const file_version_t &);
bool same_version(const file_version_t &, const file_version_t &);
const char *appearance_error(const TerminalProfile &);
bool load_terminal(int, TerminalProfile &);

// Serialized by .terminal.lock. The staged file itself is the draft. Its
// disappearance is significant: after rename we must never replay its delta.
class TerminalProfileJournal {
    struct Record {
        unsigned long magic{0x535A54434F4E4601UL};
        file_version_t parent{}, previous{}, staged{};
        char leaf[18]{};
        // Only the confirmed pre-rename snapshot is needed for a three-way merge.
        char cursor[12]{}, palette[12]{}, tabs[12]{}, padding[12]{}, shell[128]{};
        unsigned char blink{}, status{};
        int font{}, history{};
        unsigned long checksum{};

        unsigned long digest() const {
            unsigned long hash = 14695981039346656037UL;
            auto bytes = reinterpret_cast<const unsigned char *>(this);
            for (size_t i = 0; i < offsetof(Record, checksum); ++i)
                hash = (hash ^ bytes[i]) * 1099511628211UL;
            return hash;
        }
    } record_;

    std::string dir_, path_;
    file_version_t parent_, version_{};

    static bool private_file(int fd) {
        struct stat st{};
        return !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
               st.st_nlink == 1 && !(st.st_mode & 0077);
    }

    bool move(const std::string &from, const char *to, const file_version_t &source,
              const file_version_t *destination = nullptr) const {
        for (int i = 0; i < 4; ++i) {
            auto epoch = szpont_tree_epoch();
            file_version_t now{};
            if (szpont_lversion(dir_.c_str(), &now) || !same_object(now, parent_)) return false;
            if (!szpont_publish_sibling(from.c_str(), to, &source, destination, &now, epoch)) return true;
            if (errno != EAGAIN) break;
        }
        return false;
    }

    bool sync() const {
        int fd = open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        file_version_t held{}, named{};
        bool ok = !fversion(fd, &held) && same_object(held, parent_) && !fsync(fd) &&
                  !szpont_lversion(dir_.c_str(), &named) && same_object(named, held);
        return !close(fd) && ok;
    }

public:
    TerminalProfileJournal(const std::string &dir, file_version_t parent)
        : dir_(dir), path_(dir + "/.terminal.intent"), parent_(parent) {}

    static bool possible(const std::string &dir) {
        struct stat st{};
        return !dir.empty() && (!lstat((dir + "/.terminal.intent").c_str(), &st) || errno != ENOENT);
    }

    bool active() const { return version_.filesystem != 0; }
    const file_version_t &staged() const { return record_.staged; }
    std::string temp() const { return dir_ + "/" + record_.leaf; }

    bool load(TerminalProfile &base) {
        int fd = open(path_.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return errno == ENOENT;
        auto &r = record_;
        struct stat st{};
        bool ok = private_file(fd) && !fstat(fd, &st) && st.st_size == sizeof(r) && !fversion(fd, &version_);
        for (size_t pos = 0; ok && pos < sizeof(r);) {
            auto n = ::read(fd, reinterpret_cast<char *>(&r) + pos, sizeof(r) - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) ok = false;
            else pos += n;
        }
        file_version_t named{};
        if (close(fd) || !ok || szpont_lversion(path_.c_str(), &named) || !same_version(named, version_) ||
            r.magic != Record{}.magic || r.checksum != r.digest() || !same_object(r.parent, parent_) ||
            !r.staged.filesystem || same_object(r.staged, r.previous) || r.leaf[0] != '.' || r.leaf[17] ||
            strspn(r.leaf + 1, "0123456789abcdef") != 16 || r.blink > 1 || r.status > 1 ||
            r.cursor[11] || r.palette[11] || r.tabs[11] || r.padding[11] || r.shell[127]) return false;
        base = {r.font, r.cursor, bool(r.blink), r.palette, r.history, r.tabs, bool(r.status), r.padding, r.shell};
        return !appearance_error(base) && (r.previous.filesystem || base == TerminalProfile{});
    }

    ProfileRead draft(TerminalProfile &out) const {
        int fd = open(temp().c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
        if (fd < 0) return errno == ENOENT ? ProfileRead::Missing : ProfileRead::Unreadable;
        file_version_t v{};
        bool ok = private_file(fd) && !fversion(fd, &v) && same_version(v, staged()) &&
                  load_terminal(fd, out) && !fversion(fd, &v) && same_version(v, staged());
        return !close(fd) && ok ? ProfileRead::Loaded : ProfileRead::Unreadable;
    }

    bool store(const TerminalProfile &base, file_version_t previous, file_version_t source,
               const std::string &stage) {
        Record r{};
        if (stage.size() != dir_.size() + sizeof(r.leaf) || stage.compare(0, dir_.size() + 2, dir_ + "/.") ||
            stage.find_first_not_of("0123456789abcdef", dir_.size() + 2) != std::string::npos ||
            appearance_error(base) || base.shell.size() >= sizeof(r.shell)) return false;
        r.parent = parent_;
        r.previous = previous;
        r.staged = source;
        strcpy(r.leaf, stage.c_str() + dir_.size() + 1);
        strcpy(r.cursor, base.cursor_style.c_str());
        strcpy(r.palette, base.palette.c_str());
        strcpy(r.tabs, base.tab_mode.c_str());
        strcpy(r.padding, base.padding.c_str());
        strcpy(r.shell, base.shell.c_str());
        r.font = base.font_size;
        r.history = base.scrollback;
        r.blink = base.cursor_blink;
        r.status = base.status_bar;
        r.checksum = r.digest();

        auto tmp = stage + ".i";
        int fd = open(tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        bool ok = private_file(fd);
        for (size_t pos = 0; ok && pos < sizeof(r);) {
            auto n = ::write(fd, reinterpret_cast<const char *>(&r) + pos, sizeof(r) - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) ok = false;
            else pos += n;
        }
        file_version_t v{};
        ok = ok && !fsync(fd);
        bool known = !fversion(fd, &v);
        if (close(fd) || !ok || !known || !move(tmp, path_.c_str(), v, active() ? &version_ : nullptr)) {
            if (known) move(tmp, nullptr, v);
            return false;
        }
        auto old = record_;
        version_ = v;
        record_ = r;
        if (!sync()) return false;
        if (old.staged.filesystem) move(dir_ + "/" + old.leaf, nullptr, old.staged);
        return true;
    }

    bool original(file_version_t observed) const {
        return record_.previous.filesystem ? same_version(record_.previous, observed) : !observed.filesystem;
    }

    bool install() const {
        return move(temp(), (dir_ + "/terminal.conf").c_str(), staged(),
                    record_.previous.filesystem ? &record_.previous : nullptr);
    }

    bool clear(bool discard_stage = false) const {
        if (discard_stage && !move(temp(), nullptr, staged())) return false;
        return move(path_, nullptr, version_) && sync();
    }
};
} // namespace
} // namespace SzpontTerminal
