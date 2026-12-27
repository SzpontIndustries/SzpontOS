/* Private SzpontCalc crash snapshots.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_document.hpp"
#include "szpontcalc_merge.hpp"
#include <SzpontUI/Core/Utf8.hpp>
#include <cstdlib>
#include <cstring>
#include <dirent.h>

namespace CalcDocument {

struct Record {
    std::string expression, result;
    size_t corrected_line{};
};

struct Snapshot {
    Target target{};
    std::vector<Record> records;
    std::optional<Expressions> base; // absent for untitled and legacy drafts
    size_t size = sizeof(header); // header plus LF
    std::string input;
    bool edited{}, pending_sync{};

    Expressions expressions() const {
        Expressions rows;
        rows.reserve(records.size());
        for (const auto &row : records) rows.push_back(row.expression);
        return rows;
    }

    bool append(std::string expression, std::string result, size_t corrected = 0) {
        auto length = expression.size() + result.size() + 4;
        if (records.size() >= max_rows || length > max_bytes - size) return false;
        records.push_back({std::move(expression), std::move(result), corrected});
        size += length;
        return true;
    }

    // Native LP64, length-prefixed fields: no delimiter assumptions about
    // paths or partially typed text. Never serialize optional or object padding.
    std::string encode() const {
        if (input.size() > max_bytes || target.path.size() > 4096) return {};
        std::string bytes = "SZCALC02";
        auto put = [&](unsigned long n) { bytes.append(reinterpret_cast<const char *>(&n), sizeof(n)); };
        auto text = [&](const std::string &s) { put(s.size()); bytes += s; };
        auto version = [&](file_version_t v) { put(v.filesystem); put(v.inode); put(v.generation); put(v.changes); };
        put(edited | (pending_sync << 1) | (base.has_value() << 2));
        text(target.path);
        version(target.parent);
        version(target.version.value_or(file_version_t{}));
        text(input);
        put(records.size());
        for (const auto &row : records) {
            text(row.expression);
            text(row.result);
            put(row.corrected_line);
        }
        if (base) {
            put(base->size());
            for (const auto &expression : *base) text(expression);
        }
        return bytes;
    }

    bool decode(const std::string &bytes) {
        bool legacy = bytes.compare(0, 8, "SZCALC01") == 0;
        if (!legacy && bytes.compare(0, 8, "SZCALC02")) return false;
        size_t pos = 8;
        auto get = [&](unsigned long &n) {
            if (bytes.size() - pos < sizeof(n)) return false;
            std::memcpy(&n, bytes.data() + pos, sizeof(n));
            pos += sizeof(n);
            return true;
        };
        auto text = [&](std::string &s) {
            size_t n;
            if (!get(n) || n > max_bytes || n > bytes.size() - pos) return false;
            s.assign(bytes, pos, n);
            pos += n;
            return s.find('\0') == std::string::npos && SzpontUI::Utf8::valid(s);
        };
        auto version = [&](file_version_t &v) {
            return get(v.filesystem) && get(v.inode) && get(v.generation) && get(v.changes);
        };
        size_t flags, count;
        file_version_t source{};
        if (!get(flags) || flags > (legacy ? 3UL : 7UL) || !text(target.path) || target.path.size() > 4096 ||
            !version(target.parent) || !version(source) || !text(input) || !get(count) || count > max_rows)
            return false;
        edited = flags & 1;
        pending_sync = flags & 2;
        if (!target.path.empty()) {
            if (target.path.front() != '/' || !source.filesystem || !target.parent.filesystem) return false;
            target.version = source;
        } else if (pending_sync || source.filesystem) return false;
        for (size_t i = 0; i < count; ++i) {
            Record r;
            if (!text(r.expression) || !text(r.result) || !get(r.corrected_line) ||
                r.expression.empty() || r.expression.find_first_of("\r\n=") != std::string::npos ||
                r.result.empty() || r.result.find_first_not_of("0123456789.eE+-") != std::string::npos ||
                !append(std::move(r.expression), std::move(r.result), r.corrected_line)) return false;
        }
        if (flags & 4) {
            if (!target.version || !get(count) || count > max_rows) return false;
            base.emplace();
            size_t remaining = max_bytes;
            for (size_t i = 0; i < count; ++i) {
                std::string expression;
                if (!text(expression) || expression.empty() || expression.size() > remaining ||
                    expression.find_first_of("\r\n=") != std::string::npos) return false;
                remaining -= expression.size();
                base->push_back(std::move(expression));
            }
        }
        return pos == bytes.size();
    }
};

class Draft {
    Target file_{};
    Descriptor lease_{-1};
    Descriptor pending_removal_{-1};
    std::string unsynced_;

    bool finish_removal() {
        if (pending_removal_.fd < 0) return true;
        if (fsync(pending_removal_.fd)) return false;
        pending_removal_ = Descriptor(-1);
        return true;
    }

    static bool directory(std::string &path, file_version_t &id) {
        auto home = std::getenv("HOME");
        if (!home || *home != '/') return false;
        path = std::string(home) + "/.szpontcalc-recovery";
        if (mkdir(path.c_str(), 0700) && errno != EEXIST) return false;
        Descriptor dir(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        struct stat st{};
        return dir.fd >= 0 && !fstat(dir.fd, &st) && st.st_uid == geteuid() &&
               (st.st_mode & 07777) == 0700 && !fversion(dir.fd, &id);
    }

public:
    static bool scan(std::vector<Target> &files) {
        std::string path;
        file_version_t parent{};
        if (!directory(path, parent)) return false;
        auto dir = opendir(path.c_str());
        if (!dir) return false;
        while (auto entry = readdir(dir)) {
            std::string name = entry->d_name;
            if (name.compare(0, 6, "draft-") || name.size() <= 6 ||
                name.find_first_not_of("0123456789", 6) != std::string::npos) continue;
            Target file{path + "/" + name, parent, std::nullopt};
            file_version_t v{};
            if (szpont_lversion(file.path.c_str(), &v)) continue;
            file.version = v;
            files.push_back(std::move(file));
        }
        closedir(dir);
        return true;
    }

    bool acquire(const Target &file, Snapshot &snapshot) {
        if (!file.version) return false;
        Descriptor lock(open(file.path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        struct stat st{};
        file_version_t id{};
        std::string bytes;
        Target checked = file;
        if (lock.fd < 0 || fstat(lock.fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
            st.st_uid != geteuid() || (st.st_mode & 07777) != 0600 || flock(lock.fd, LOCK_EX | LOCK_NB) ||
            fversion(lock.fd, &id) || !same(id, *file.version) || id.changes != file.version->changes ||
            !read_sheet(checked, bytes, 4 * max_bytes).empty() || !snapshot.decode(bytes)) return false;
        file_ = file;
        std::swap(lock.fd, lease_.fd);
        return true;
    }

    bool store(const Snapshot &snapshot) {
        if (!finish_removal()) return false;
        std::string path;
        file_version_t id{};
        if (!directory(path, id)) return false;
        if (!file_.version) {
            unsigned long nonce;
            if (getentropy(&nonce, sizeof(nonce))) return false;
            file_ = {path + "/draft-" + std::to_string(nonce), id, std::nullopt};
        } else if (!same(id, file_.parent)) return false;
        auto bytes = snapshot.encode();
        if (bytes.empty()) return false;
        // A failed directory sync still published the locked inode. Retry that
        // sync without needing space for a second copy of the same snapshot.
        if (bytes == unsynced_) {
            if (!confirm_sync(file_).empty()) return false;
            unsynced_.clear();
            return true;
        }
        bool published;
        bool ok = save_sheet(file_, bytes, published, &lease_).empty();
        if (ok) unsynced_.clear();
        else if (published) unsynced_ = std::move(bytes);
        return ok;
    }

    bool discard() {
        if (!file_.version) return finish_removal();
        Descriptor dir(open(folder(file_.path).c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            file_version_t id{};
            if (dir.fd < 0 || fversion(dir.fd, &id) || !same(id, file_.parent)) return false;
            if (!szpont_publish_sibling(file_.path.c_str(), nullptr, &*file_.version, nullptr, &id, epoch)) {
                file_ = {};
                unsynced_.clear();
                lease_ = Descriptor(-1);
                pending_removal_ = std::move(dir);
                return finish_removal();
            }
            if (errno != EAGAIN) break;
        }
        return false;
    }
};
} // namespace CalcDocument
