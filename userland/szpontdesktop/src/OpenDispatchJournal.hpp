#pragma once

#include "DocumentLaunch.hpp"
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

// Immutable plan followed by small, chained frames. A dispatch never starts
// until its entire intent frame is durable. A torn final frame therefore
// leaves either the previous selection or an unresolved intent, never success.
class OpenDispatchJournal {
    static constexpr std::string_view magic = "SzpontOpen/1\n";
    static constexpr size_t capacity = 64 * 1024 * 1024;
    int fd{-1}, dir{-1};
    std::string path;
    file_version_t held{};
    unsigned long chain{14695981039346656037UL};
    size_t end{};

    bool attached() const {
        file_version_t named{};
        return !szpont_lversion(path.c_str(), &named) && DocumentLaunch::same_object(held, named) &&
               held.changes == named.changes;
    }

    static bool sync(int file) {
        while (fsync(file)) if (errno != EINTR) return false;
        return true;
    }

    bool write_bytes(std::string_view bytes) {
        while (!bytes.empty()) {
            ssize_t n = write(fd, bytes.data(), bytes.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            bytes.remove_prefix(n);
        }
        return true;
    }

    bool write_all(std::string_view bytes) {
        return write_bytes(bytes) && sync(fd) && !fversion(fd, &held);
    }

    bool directory(const char *name) {
        path = name;
        auto slash = path.rfind('/');
        auto parent = slash == path.npos ? "." : path.substr(0, slash + 1);
        dir = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        return dir >= 0;
    }

public:
    // The first word of a legacy plan is a boolean (use defaults). Tag 2
    // introduces a positioned list: defaults, rooted prefix, count, then
    // (operand, line, column) triples. Groups and event frames are unchanged.
    static constexpr unsigned long positioned_plan = 2;
    // Tag 3 retains the triples, partitioned in order into editor runs.
    // Delivery frames still identify every record handed off in one exec.
    static constexpr unsigned long grouped_positions = 3;
    // Same grouped plan, with a checked encoding name after each column.
    static constexpr unsigned long encoded_positions = 5;
    // Source positions stay in input order. Directory groups reference
    // non-contiguous indices and store the source MIME, not inode/directory.
    static constexpr unsigned long reveal_positions = 6, reveal_matches = 7;
    // V2 keeps the literal decimal fields or the complete SZGREP1 snapshot
    // (including context). Delivery and correction frames still use hit indices.
    static constexpr unsigned long reveal_positions_v2 = 8, reveal_matches_v2 = 9;
    // Literal files0 records, optional named manifest guard, atomic window receipts.
    static constexpr unsigned long reveal_files = 10;
    // Wrap document plans with a named input guard and per-run Exec snapshots.
    static constexpr unsigned long associations = 11;
    // Literal coordinates plus the original SZPOS1 encoding and revision field.
    static constexpr unsigned long versioned_positions = 12, reveal_versioned = 13;
    // A chained edit refers to immutable source/position indices, never paths
    // supplied by a subsequent invocation.
    static constexpr unsigned long renewal = 5, renewal_version = 1;

    // Outside the v1 delivery result range. One frame commits the entire edit.
    static constexpr unsigned long correction = 4, correction_version = 1;
    bool current() const { return attached(); }
    bool aliases(const file_version_t &file) const { return DocumentLaunch::same_object(held, file); }
    OpenDispatchJournal() = default;
    OpenDispatchJournal(const OpenDispatchJournal &) = delete;
    ~OpenDispatchJournal() {
        if (fd >= 0) close(fd);
        if (dir >= 0) close(dir);
    }

    // v1: little-endian 64-bit words and length-prefixed byte strings.
    struct Writer {
        std::string data;
        void word(unsigned long n) {
            for (int i = 0; i < 8; ++i, n >>= 8) data += static_cast<char>(n & 255);
        }
        void text(std::string_view s) { word(s.size()); data += s; }
        void version(const file_version_t &v) {
            word(v.filesystem); word(v.inode); word(v.generation); word(v.changes);
        }
    };

    struct Reader {
        std::string_view data;
        bool word(unsigned long &value) {
            if (data.size() < 8) return false;
            value = 0;
            for (int i = 7; i >= 0; --i) value = (value << 8) | static_cast<unsigned char>(data[i]);
            data.remove_prefix(8);
            return true;
        }
        bool text(std::string &s, size_t limit = PATH_MAX - 1) {
            size_t n;
            if (!word(n) || !n || n > limit || n > data.size() || data.substr(0, n).find('\0') != data.npos)
                return false;
            s = data.substr(0, n);
            data.remove_prefix(n);
            return true;
        }
        bool version(file_version_t &v) {
            return word(v.filesystem) && v.filesystem && word(v.inode) && word(v.generation) && word(v.changes);
        }
    };

    // Protect the length separately so a damaged frame cannot masquerade as
    // an interrupted write of a larger frame.
    std::string frame(const Writer &body) {
        Writer out;
        out.word(body.data.size());
        out.word(~body.data.size());
        out.data += body.data;
        chain = DocumentLaunch::checksum(chain, out.data);
        out.word(chain);
        return out.data;
    }

    bool create(const char *name, const Writer &plan) {
        if (!directory(name)) return false;
        std::string temp = path.substr(0, path.rfind('/') + 1) + ".xdg-state.XXXXXX";
        fd = mkstemp(temp.data());
        if (fd < 0) return false;
        std::string bytes(magic);
        bytes += frame(plan);
        end = bytes.size();
        if (end > capacity / 2 + 8 * 1024 * 1024 || fcntl(fd, F_SETFD, FD_CLOEXEC) ||
            flock(fd, LOCK_EX | LOCK_NB) || !write_all(bytes) ||
            szpont_publish_file(temp.c_str(), name, RENAME_NOREPLACE, &held, nullptr)) {
            if (!fversion(fd, &held)) szpont_publish_file(temp.c_str(), nullptr, 0, &held, nullptr);
            return false;
        }
        return sync(dir) && attached();
    }

    template<class Decode>
    bool load(const char *name, bool writable, Decode decode) {
        if (!directory(name)) return false;
        fd = open(name, (writable ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
        struct stat st{};
        if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
            st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0022) || st.st_size <= 0 ||
            static_cast<size_t>(st.st_size) > capacity || fversion(fd, &held)) return false;
        std::string bytes(st.st_size, '\0');
        for (size_t at = 0; at < bytes.size();) {
            ssize_t n = read(fd, bytes.data() + at, bytes.size() - at);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            at += n;
        }
        if (!attached() || bytes.compare(0, magic.size(), magic)) return false;
        end = magic.size();
        while (bytes.size() - end >= 16) {
            Reader input{std::string_view(bytes).substr(end)};
            size_t length, inverse, sum;
            if (!input.word(length) || !input.word(inverse) || length != ~inverse || !length || length > capacity)
                return false;
            if (input.data.size() < length + 8) break;
            Reader body{input.data.substr(0, length)};
            input.data.remove_prefix(length);
            chain = DocumentLaunch::checksum(chain, std::string_view(bytes).substr(end, 16 + length));
            if (!input.word(sum) || sum != chain || !decode(body, end == magic.size()) || !body.data.empty())
                return false;
            end += length + 24;
        }
        return end > magic.size() && attached();
    }

    bool append(const Writer &event) {
        auto bytes = frame(event);
        if (!attached() || bytes.size() > capacity - end || lseek(fd, end, SEEK_SET) != static_cast<off_t>(end))
            return false;
        // Only an incomplete last frame can extend past the verified prefix.
        struct stat st{};
        if (fstat(fd, &st) || (st.st_size != static_cast<off_t>(end) && (ftruncate(fd, end) || !sync(fd)))) return false;
        end += bytes.size();
        return write_all(bytes) && attached();
    }

    // Copy only complete frames, then
    // compare both file versions in the rename, including against non-locking writers.
    template<class Prepare, class Validate>
    bool publish_edit(Prepare prepare, Validate validate) {
        OpenDispatchJournal staged;
        std::string temp = path.substr(0, path.rfind('/') + 1) + ".xdg-edit.XXXXXX";
        staged.fd = mkstemp(temp.data());
        if (staged.fd < 0) return false;
        auto stage = [&]() {
            if (fcntl(staged.fd, F_SETFD, FD_CLOEXEC) || flock(staged.fd, LOCK_EX | LOCK_NB) ||
                lseek(fd, 0, SEEK_SET) != 0) return false;
            char buffer[16384];
            for (size_t at = 0; at < end;) {
                ssize_t n = read(fd, buffer, end - at < sizeof(buffer) ? end - at : sizeof(buffer));
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0 || !staged.write_bytes({buffer, static_cast<size_t>(n)})) return false;
                at += n;
            }
            // Staging can itself change the candidate's parent directory.
            Writer edit;
            if (!attached() || !prepare(edit)) return false;
            auto bytes = frame(edit);
            staged.end = end + bytes.size();
            return bytes.size() <= capacity - end && staged.write_all(bytes) && validate() && attached() &&
                   !szpont_publish_file(temp.c_str(), path.c_str(), 0, &staged.held, &held);
        };
        if (!stage()) {
            if (!fversion(staged.fd, &staged.held))
                szpont_publish_file(temp.c_str(), nullptr, 0, &staged.held, nullptr);
            return false;
        }
        // Continue appending intents to the locked replacement without a
        // close/reopen gap. frame() already advanced this journal's chain.
        std::swap(fd, staged.fd);
        held = staged.held;
        end = staged.end;
        return sync(dir) && attached();
    }

    bool discard() const {
        return attached() && !szpont_publish_file(path.c_str(), nullptr, 0, &held, nullptr) && sync(dir);
    }
};
} // namespace SzpontDesktop
