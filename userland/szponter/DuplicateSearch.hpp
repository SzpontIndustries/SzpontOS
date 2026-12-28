#pragma once

#include "Locale.hpp"

#include "FileOperations.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <set>
#include <tuple>
#include <unistd.h>

namespace Szponter::FileOperations::DuplicateSearch {

// Bound both the index (including traversed directories) and the UI/undo batch.
constexpr size_t index_limit = 32768, result_limit = 4096;
using Identity = std::tuple<unsigned long, unsigned long, unsigned long>;
inline Identity identity(file_version_t v) { return {v.filesystem, v.inode, v.generation}; }
inline bool matches(file_version_t a, file_version_t b) {
    return a.filesystem && identity(a) == identity(b) && a.changes == b.changes;
}

struct Handle {
    int fd{-1};
    Handle() = default;
    Handle(const Handle &) = delete;
    ~Handle() { if (fd >= 0) close(fd); }

    // O_NOFOLLOW on just the leaf would still allow a replaced ancestor.
    bool open_path(const std::string &path, bool directory, file_version_t *parent = nullptr) {
        if (path.empty() || path[0] != '/' || path.size() > 255) return false;
        constexpr int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
        fd = open("/", flags | O_DIRECTORY);
        if (fd < 0) return false;
        for (size_t pos = 1; pos < path.size();) {
            auto end = path.find('/', pos);
            auto part = path.substr(pos, end - pos);
            bool last = end == std::string::npos;
            if (part.empty() || part == "." || part == ".." || part.size() > 127) return false;
            if (last && parent && fversion(fd, parent)) return false;
            int next = openat(fd, part.c_str(), flags | (last && !directory ? 0 : O_DIRECTORY));
            if (next < 0) return false;
            close(fd);
            fd = next;
            if (last) break;
            pos = end + 1;
        }
        return true;
    }

    bool stable(const Source &source) const {
        file_version_t v{};
        return !fversion(fd, &v) && matches(source.version, v) &&
               !szpont_lversion(source.path.c_str(), &v) && matches(source.version, v);
    }

    bool document(const Source &source, size_t &size) {
        struct stat st{};
        if (!open_path(source.path, false) || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
            st.st_size < 0 || !stable(source)) return false;
        size = size_t(st.st_size);
        return true;
    }

    bool read_at(Progress &p, char *data, size_t n, size_t offset) const {
        while (n && !p.stop) {
            auto got = pread(fd, data, n, offset);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            data += got;
            offset += got;
            n -= got;
            p.total_bytes += got;
        }
        return !n && !p.stop;
    }
};

// Forward-only cursor, also used for the disjoint head and tail samples.
// lseek changes the file position; payload reads always use pread.
struct Range {
    size_t end{};
    bool hole{};

    bool locate(Progress &p, int fd, size_t at, size_t size) {
        if (p.stop) return false;
        if (at < end) return true;
        auto seek = [&](int mode) {
            off_t next;
            do { next = lseek(fd, at, mode); } while (next < 0 && errno == EINTR && !p.stop);
            return next;
        };
        auto next = seek(SEEK_DATA);
        if (next < 0 && errno == ENXIO) {
            hole = true;
            end = size;
            return true;
        }
        hole = next >= 0 && size_t(next) > at;
        if (next >= 0 && size_t(next) == at) next = seek(SEEK_HOLE);
        if (next < 0) {
            if (errno != EINVAL && errno != ENOTSUP && errno != ENOSYS && errno != ESPIPE) return false;
            end = size; // No range support: read the rest of this file sequentially.
            return true;
        }
        end = size_t(next);
        return end > at && (hole ? end < size : end <= size);
    }
};

enum class Match { Equal, Different, Unavailable, LeftUnavailable };

inline Match compare_pair(Progress &p, const Source &a, const Source &b) {
    Handle left, right;
    size_t x, y;
    if (p.stop || identity(a.version) == identity(b.version)) return Match::Unavailable;
    if (!left.document(a, x)) return Match::LeftUnavailable;
    if (!right.document(b, y)) return Match::Unavailable;
    if (x != y) return Match::Different;
    Range l, r;
    char first[32768], second[32768];
    static constexpr char zeros[sizeof(first)]{};
    for (size_t offset = 0; offset < x;) {
        if (!l.locate(p, left.fd, offset, x)) return Match::LeftUnavailable;
        if (!r.locate(p, right.fd, offset, x)) return Match::Unavailable;
        auto end = std::min(l.end, r.end);
        if (l.hole && r.hole) {
            offset = end;
            continue;
        }
        auto length = std::min(sizeof(first), end - offset);
        if (!l.hole && !left.read_at(p, first, length, offset)) return Match::LeftUnavailable;
        if (!r.hole && !right.read_at(p, second, length, offset)) return Match::Unavailable;
        if (memcmp(l.hole ? zeros : first, r.hole ? zeros : second, length)) return Match::Different;
        offset += length;
    }
    if (!left.stable(a)) return Match::LeftUnavailable;
    return !p.stop && right.stable(b) ? Match::Equal : Match::Unavailable;
}

inline Match compare(Progress &p, const Source &a, const Source &b) {
    auto match = compare_pair(p, a, b);
    return match == Match::LeftUnavailable ? Match::Unavailable : match;
}

// Only a rejection filter. Even a matching fingerprint must pass compare().
inline bool fingerprint(Progress &p, const DuplicateFile &file, unsigned long &hash, bool full) {
    Handle input;
    size_t size;
    if (!input.document(file.file, size) || size != file.size) return false;
    char buffer[32768];
    hash = 14695981039346656037UL;
    constexpr unsigned long prime = 1099511628211UL;
    Range range;
    auto part = [&](size_t at, size_t limit) {
        while (at < limit) {
            if (!range.locate(p, input.fd, at, size)) return false;
            auto end = std::min(range.end, limit);
            if (range.hole) {
                // FNV-1a on n zero bytes multiplies by prime^n modulo 2^64.
                auto factor = prime;
                for (size_t n = end - at; n; n >>= 1) {
                    if (n & 1) hash *= factor;
                    factor *= factor;
                }
                at = end;
                continue;
            }
            auto length = std::min(sizeof(buffer), end - at);
            if (!input.read_at(p, buffer, length, at)) return false;
            for (size_t i = 0; i < length; ++i) hash = (hash ^ (unsigned char)buffer[i]) * prime;
            at += length;
        }
        return true;
    };
    bool ok = !full && size > 8192 ? part(0, 4096) && part(size - 4096, size) : part(0, size);
    return ok && !p.stop && input.stable(file.file);
}

class Scan {
    Progress &progress;
    const std::string &trash;
    std::set<Identity> seen;
    std::map<size_t, DuplicateGroup> sizes;
    bool incomplete{}, limited{};
    size_t count{};

    void classify(DuplicateGroup &candidates, Result &result) {
        // Avoid quadratic reads for large families with common headers and trailers.
        bool full = candidates.front().size > 8192 && candidates.size() > 8;
        std::map<unsigned long, std::vector<DuplicateGroup>> buckets;
        for (auto &file : candidates) {
            if (progress.stop || count >= result_limit) break;
            unsigned long hash = 0;
            if (full && !fingerprint(progress, file, hash, true)) { incomplete = true; continue; }
            auto &groups = buckets[hash];
            auto it = groups.begin();
            bool skip = false;
            while (it != groups.end()) {
                auto match = compare_pair(progress, it->front().file, file.file);
                if (progress.stop) return;
                if (match == Match::Equal) break;
                if (match == Match::Different) { ++it; continue; }
                incomplete = true;
                if (match == Match::Unavailable) { skip = true; break; }
                // The representative failed. Retry with a previously verified
                // peer, counting only groups with at least two surviving names.
                if (it->size() == 1) {
                    it = groups.erase(it);
                } else {
                    count -= it->size() == 2 ? 2 : 1;
                    it->front() = std::move(it->back());
                    it->pop_back();
                }
            }
            if (progress.stop) return;
            if (skip) continue;
            if (it == groups.end()) {
                groups.emplace_back().push_back(std::move(file));
                continue;
            }
            auto added = it->size() == 1 ? 2u : 1u;
            if (count + added > result_limit) { limited = true; break; }
            count += added;
            it->push_back(std::move(file));
        }
        for (auto &[hash, groups] : buckets)
            for (auto &group : groups) if (group.size() > 1) result.duplicates.push_back(std::move(group));
    }

    void visit(const Source &source, file_version_t parent, const struct stat &st, unsigned depth) {
        if (progress.stop || limited) return;
        const auto &path = source.path;
        if (path == trash || path.rfind(trash + "/", 0) == 0 || reserved_trash_path(path)) return;
        if (!source.version.filesystem || path.size() > 255 || depth > 64) { incomplete = true; return; }
        if (seen.size() >= index_limit) { limited = true; return; }
        if (!seen.insert(identity(source.version)).second) return;
        if (S_ISREG(st.st_mode) && st.st_size >= 0) {
            sizes[size_t(st.st_size)].push_back({source, parent, size_t(st.st_size)});
            return;
        }
        if (!S_ISDIR(st.st_mode)) return;
        Handle folder;
        if (!folder.open_path(path, true) || !folder.stable(source)) { incomplete = true; return; }
        DIR *dir = fdopendir(folder.fd);
        if (!dir) { incomplete = true; return; }
        folder.fd = -1;
        while (!progress.stop && !limited) {
            errno = 0;
            auto *entry = readdir(dir);
            if (!entry) {
                if (errno == EINTR) continue;
                if (errno) incomplete = true;
                break;
            }
            std::string name(entry->d_name);
            if (name == "." || name == "..") continue;
            ++progress.total_entries;
            struct stat child{};
            if (fstatat(dirfd(dir), name.c_str(), &child, AT_SYMLINK_NOFOLLOW)) { incomplete = true; continue; }
            if (!S_ISREG(child.st_mode) && !S_ISDIR(child.st_mode)) continue;
            Source next{path == "/" ? path + name : path + "/" + name};
            if (next.path.size() > 255 || szpont_lversion(next.path.c_str(), &next.version)) { incomplete = true; continue; }
            visit(next, source.version, child, depth + 1);
        }
        file_version_t after{};
        if (fversion(dirfd(dir), &after) || !matches(source.version, after) ||
            szpont_lversion(path.c_str(), &after) || !matches(source.version, after)) incomplete = true;
        if (closedir(dir)) incomplete = true;
    }

public:
    Scan(Progress &p, const std::string &root) : progress(p), trash(root) {}

    Result run(const std::vector<Source> &roots) {
        for (const auto &source : roots) {
            if (progress.stop || limited) break;
            ++progress.item;
            Handle root;
            struct stat st{};
            file_version_t parent{};
            if (!root.open_path(source.path, false, &parent) || fstat(root.fd, &st) || !root.stable(source)) {
                incomplete = true;
                continue;
            }
            visit(source, parent, st, 0);
        }
        progress.phase = Phase::Verifying;
        Result result;
        for (auto &[size, files] : sizes) {
            if (progress.stop || count >= result_limit) break;
            if (files.size() < 2) continue;
            std::map<unsigned long, DuplicateGroup> samples;
            for (auto &file : files) {
                if (progress.stop) break;
                unsigned long hash;
                if (!fingerprint(progress, file, hash, false)) { incomplete = true; continue; }
                samples[hash].push_back(std::move(file));
            }
            for (auto &[key, candidates] : samples) {
                if (progress.stop || count >= result_limit) break;
                if (candidates.size() > 1) classify(candidates, result);
            }
        }
        // Earlier matches may have changed during a long scan of other sizes.
        for (auto &group : result.duplicates) {
            if (progress.stop) break;
            group.erase(std::remove_if(group.begin(), group.end(), [&](auto &doc) {
                if (progress.stop) return true;
                Handle h;
                size_t size;
                struct stat st{};
                if (h.document(doc.file, size) && size == doc.size && !fstat(h.fd, &st) && h.stable(doc.file)) {
                    // The scan lists only one name per inode. Any other link keeps its blocks alive.
                    if (st.st_nlink == 1 && st.st_blocks <= SIZE_MAX / 512)
                        doc.reclaimable = st.st_blocks * 512;
                    return false;
                }
                incomplete = true;
                return true;
            }), group.end());
        }
        auto &groups = result.duplicates;
        groups.erase(std::remove_if(groups.begin(), groups.end(), [](auto &g) { return g.size() < 2; }), groups.end());
        if (progress.stop) return {false, ECANCELED, tr("Duplicate search cancelled.", "Anulowano wyszukiwanie duplikatów.")};
        result.ok = true;
        result.detail = tr("Groups: ", "Grupy: ") + std::to_string(result.duplicates.size());
        if (limited || count >= result_limit) result.detail += tr(" · result limit", " · limit wyników");
        if (incomplete) result.detail += tr(" · changes or errors skipped", " · pominięto zmiany lub błędy");
        return result;
    }
};

} // namespace Szponter::FileOperations::DuplicateSearch
