/* Private SzpontCalc crash snapshots.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_history_codec.hpp"
#include "szpontcalc_numbers.hpp"
#include <SzpontUI/Core/Utf8.hpp>
#include <cstdlib>
#include <cstring>
#include <dirent.h>

namespace CalcDocument {

// Current rows, base, review and input plus the independently bounded history.
constexpr size_t max_snapshot_bytes = 9 * max_bytes;

struct RowInput {
    size_t index;
    bool insert;
};

struct Snapshot {
    Target target{};
    std::vector<Record> records;
    std::optional<Expressions> base; // untitled sheets retain a base only during offline review
    std::optional<MergeReview> review;
    size_t size = sizeof(header); // header plus LF
    std::string input;
    std::optional<RowInput> row_input;
    bool edited{}, pending_sync{};
    BindingConflict conflict{}; // diagnostic only; never restores publication consent
    RowHistory history;
    size_t selection = max_rows; // default to the newest row on a fresh open
    std::vector<size_t> marks; // additional multiple selection in newest-first view order
    bool history_lost{};

    bool unsaved() const { return history.dirty() || edited || pending_sync || review || conflict != BindingConflict::None; }
    bool needs_draft() const { return unsaved() || !history.empty(); }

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
        // Detached working copies retain the canonical v6 payload.
        bool unresolved = target.version && conflict != BindingConflict::None;
        std::string bytes = unresolved ? "SZCALC07" : "SZCALC06";
        auto put = [&](unsigned long n) { bytes.append(reinterpret_cast<const char *>(&n), sizeof(n)); };
        auto text = [&](const std::string &s) { put(s.size()); bytes += s; };
        auto version = [&](file_version_t v) { put(v.filesystem); put(v.inode); put(v.generation); put(v.changes); };
        put(edited | (pending_sync << 1) | (base.has_value() << 2) | (review.has_value() << 3) |
            (row_input.has_value() << 4) | (history.dirty() << 5) |
            (unresolved ? static_cast<size_t>(conflict) << 6 : 0));
        text(target.path);
        version(target.parent);
        version(target.version.value_or(file_version_t{}));
        auto cached = input;
        if (!edited) canonicalize(cached, true);
        text(cached);
        put(records.size());
        if (row_input) {
            if (!edited || review || row_input->index >= records.size()) return {};
            put(row_input->index);
            put(row_input->insert);
        }
        auto write_row = [&](const Record &row) {
            text(row.expression);
            text(row.result);
            put(row.corrected_line);
        };
        for (const auto &row : records) write_row(row);
        if (base) {
            put(base->size());
            for (const auto &expression : *base) text(expression);
        }
        if (review) {
            version(review->parent);
            version(review->version);
            put(review->disk.size());
            for (const auto &expression : review->disk) text(expression);
            auto expressions = [&](const Expressions &rows) {
                put(rows.size());
                for (const auto &row : rows) text(row);
            };
            put(review->decisions.size());
            for (const auto &decision : review->decisions) {
                const auto &key = decision.identity;
                put(key.first); put(key.end);
                expressions(key.base); expressions(key.local); expressions(key.disk);
                expressions(key.before); expressions(key.after);
                put(static_cast<unsigned char>(decision.choice));
            }
        }
        auto start = bytes.size();
        put(records.empty() ? 0 : std::min(selection, records.size() - 1));
        HistoryCodec::encode(history, marks, put, write_row);
        put(HistoryCodec::checksum(std::string_view(bytes).substr(start)));
        return bytes.size() <= max_snapshot_bytes ? std::move(bytes) : std::string{};
    }

    bool decode(const std::string &bytes) {
        if (bytes.size() > max_snapshot_bytes || bytes.size() < 8) return false;
        *this = Snapshot{};
        bool unresolved = bytes.compare(0, 8, "SZCALC07") == 0;
        bool modern = unresolved || bytes.compare(0, 8, "SZCALC06") == 0;
        bool positional = bytes.compare(0, 8, "SZCALC05") == 0;
        size_t allowed = (modern || positional) ? 63 : bytes.compare(0, 8, "SZCALC01") == 0 ? 3 :
                         bytes.compare(0, 8, "SZCALC02") == 0 ? 7 :
                         bytes.compare(0, 8, "SZCALC03") == 0 ? 15 : 31;
        if (allowed == 31 && bytes.compare(0, 8, "SZCALC04")) return false;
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
        if (!get(flags)) return false;
        if (unresolved) {
            auto kind = flags >> 6;
            if (!kind || kind > static_cast<size_t>(BindingConflict::Modified)) return false;
            conflict = static_cast<BindingConflict>(kind);
            flags &= 63;
        }
        if (flags > allowed || !text(target.path) || target.path.size() > 4096 ||
            !version(target.parent) || !version(source) || !text(input) || !get(count) || count > max_rows)
            return false;
        edited = flags & 1;
        // Unfinished edits are verbatim; committed input is a result cache.
        if (!edited) canonicalize(input, true);
        pending_sync = flags & 2;
        if (flags & 16) {
            size_t index, insert;
            if (!edited || (flags & 8) || !get(index) || index >= count || !get(insert) || insert > 1)
                return false;
            row_input = RowInput{index, insert != 0};
        }
        if (!target.path.empty()) {
            if (target.path.front() != '/' || !source.filesystem || !target.parent.filesystem) return false;
            target.version = source;
        } else if (unresolved || pending_sync || source.filesystem) return false;
        auto read_row = [&](Record &r) {
            if (!text(r.expression) || !text(r.result) || !get(r.corrected_line) ||
                r.expression.empty() || r.expression.find_first_of("\r\n=") != std::string::npos ||
                r.result.empty() || r.result.find_first_not_of("0123456789.eE+-") != std::string::npos) return false;
            // Older drafts kept the typed separator. Normalize before the
            // history replay checks, including both sides of every edit.
            canonicalize(r.expression, true);
            return true;
        };
        for (size_t i = 0; i < count; ++i) {
            Record r;
            if (!read_row(r) || !append(std::move(r.expression), std::move(r.result), r.corrected_line)) return false;
        }
        // Portable reviews can also be checkpointed locally. Both operands
        // are embedded; neither file version may be used for publication.
        bool offline = !target.version && modern && (flags & 8);
        auto rows = [&](Expressions &out) {
            if ((!target.version && !offline) || !get(count) || count > max_rows) return false;
            size_t remaining = max_bytes;
            for (size_t i = 0; i < count; ++i) {
                std::string expression;
                if (!text(expression) || expression.empty() || expression.size() > remaining ||
                    expression.find_first_of("\r\n=") != std::string::npos) return false;
                remaining -= expression.size();
                canonicalize(expression, true);
                out.push_back(std::move(expression));
            }
            return true;
        };
        if ((flags & 4) && !rows(base.emplace())) return false;
        if (flags & 8) {
            auto &state = review.emplace();
            if (!base || !version(state.parent) || !version(state.version) ||
                (offline ? (state.parent.filesystem || state.version.filesystem) :
                           (!state.parent.filesystem || !state.version.filesystem)) || !rows(state.disk)) return false;
            if (modern) {
                size_t decisions;
                auto expressions = [&](Expressions &out) {
                    size_t n;
                    if (!get(n) || n > max_rows) return false;
                    for (size_t i = 0; i < n; ++i) {
                        std::string expression;
                        if (!text(expression) || expression.empty() ||
                            expression.find_first_of("\r\n=") != std::string::npos) return false;
                        canonicalize(expression, true);
                        out.push_back(std::move(expression));
                    }
                    return true;
                };
                if (!get(decisions) || decisions > max_rows) return false;
                for (size_t i = 0; i < decisions; ++i) {
                    Decision d;
                    unsigned long choice;
                    if (!get(d.identity.first) || !get(d.identity.end) || d.identity.first > d.identity.end ||
                        d.identity.end > base->size() || !expressions(d.identity.base) ||
                        !expressions(d.identity.local) || !expressions(d.identity.disk) ||
                        !expressions(d.identity.before) || !expressions(d.identity.after) || !get(choice) ||
                        (choice != 'L' && choice != 'D' && choice != 'B')) return false;
                    d.choice = static_cast<char>(choice);
                    if (d.identity.base.size() != d.identity.end - d.identity.first ||
                        d.identity.before.size() > 1 || d.identity.after.size() > 1) return false;
                    state.decisions.push_back(std::move(d));
                }
            } else {
                if (!text(state.legacy_decisions) || state.legacy_decisions.size() > 2 * max_rows ||
                    state.legacy_decisions.find_first_not_of("LDB") != std::string::npos) return false;
            }
        }
        if (!modern && !positional) {
            history.reset(true); // legacy drafts did not distinguish row dirtiness
            return pos == bytes.size();
        }
        if (bytes.size() - pos >= sizeof(size_t)) {
            auto end = bytes.size() - sizeof(size_t);
            size_t checksum;
            std::memcpy(&checksum, bytes.data() + end, sizeof(checksum));
            if (checksum == HistoryCodec::checksum(std::string_view(bytes).substr(pos, end - pos)) &&
                HistoryCodec::decode(*this, get, read_row) && pos == end && history.dirty() == bool(flags & 32))
                return true;
        }
        drop_history(bool(flags & 32));
        selection = max_rows;
        marks.clear();
        return true;
    }

    void drop_history(bool was_dirty) {
        history.reset(was_dirty || (base ? expressions() != *base : !records.empty()) ||
                      std::any_of(records.begin(), records.end(), [](const auto &r) { return r.corrected_line != 0; }));
        history_lost = true;
    }
};

inline bool same_binding(const Target &a, const Target &b) {
    return a.path == b.path && a.version && b.version && same(a.parent, b.parent) &&
           same(*a.version, *b.version) && a.version->changes == b.version->changes;
}

class Draft {
    friend class DraftArchive;
    friend class ExportJournal;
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
        if (!home || *home != '/') { errno = EACCES; return false; }
        path = std::string(home) + "/.szpontcalc-recovery";
        if (mkdir(path.c_str(), 0700) && errno != EEXIST) return false;
        Descriptor dir(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        struct stat st{};
        if (dir.fd < 0 || fstat(dir.fd, &st)) return false;
        if (st.st_uid != geteuid() || (st.st_mode & 07777) != 0700) { errno = EACCES; return false; }
        return !fversion(dir.fd, &id);
    }

public:
    static bool scan(std::vector<Target> &files, std::string_view prefix = "draft-") {
        std::string path;
        file_version_t parent{};
        if (!directory(path, parent)) return false;
        auto dir = opendir(path.c_str());
        if (!dir) return false;
        for (;;) {
            errno = 0;
            auto entry = readdir(dir);
            if (!entry) break;
            std::string name = entry->d_name;
            if (name.compare(0, prefix.size(), prefix) || name.size() <= prefix.size() ||
                name.find_first_not_of("0123456789", prefix.size()) != std::string::npos) continue;
            Target file{path + "/" + name, parent, std::nullopt};
            file_version_t v{};
            if (szpont_lversion(file.path.c_str(), &v)) continue;
            file.version = v;
            files.push_back(std::move(file));
        }
        bool complete = !errno;
        return !closedir(dir) && complete;
    }

    template<class Payload>
    bool acquire(const Target &file, Payload &snapshot, std::string *raw = nullptr, size_t limit = max_snapshot_bytes) {
        if (!file.version) return false;
        Descriptor lock(open(file.path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        struct stat st{};
        file_version_t id{};
        std::string bytes;
        Target checked = file;
        if (lock.fd < 0 || fstat(lock.fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
            st.st_uid != geteuid() || (st.st_mode & 07777) != 0600 || flock(lock.fd, LOCK_EX | LOCK_NB) ||
            fversion(lock.fd, &id) || !same(id, *file.version) || id.changes != file.version->changes ||
            !read_sheet(checked, bytes, limit).empty() || !snapshot.decode(bytes)) return false;
        file_ = file;
        std::swap(lock.fd, lease_.fd);
        if (raw) *raw = std::move(bytes);
        return true;
    }

    // All supported snapshot formats share this prefix. Replace only the
    // location fields, leaving even the serialized undo history byte-for-byte.
    bool rebind(std::string bytes, const Target &from, const Target &to) {
        constexpr size_t start = 8 + sizeof(size_t); // magic and flags
        constexpr size_t fields = 9 * sizeof(size_t); // path length and two versions
        std::string location;
        auto put = [&](size_t n) { location.append(reinterpret_cast<const char *>(&n), sizeof(n)); };
        auto version = [&](const file_version_t &v) {
            put(v.filesystem); put(v.inode); put(v.generation); put(v.changes);
        };
        put(to.path.size());
        location += to.path;
        version(to.parent);
        version(*to.version);
        bytes.replace(start, fields + from.path.size(), location);
        if (bytes.size() > max_snapshot_bytes) return false;
        bool published;
        return save_sheet(file_, bytes, published, &lease_).empty();
    }

    static bool owns_path(const Target &file) {
        std::string dir;
        file_version_t id{};
        if (!directory(dir, id) || !same(id, file.parent) || folder(file.path) != dir) return false;
        auto leaf = file.path.substr(dir.size() + 1);
        return leaf.size() > 6 && !leaf.compare(0, 6, "draft-") &&
               leaf.find_first_not_of("0123456789", 6) == leaf.npos;
    }

    std::string plan_store(SavePlan &plan, const Snapshot &snapshot) const {
        if (!snapshot.needs_draft()) return {};
        std::string path;
        file_version_t id{};
        if (!directory(path, id)) return failure(errno ? errno : EACCES);
        if (file_.version && !same(id, file_.parent)) return failure(EAGAIN);
        auto bytes = snapshot.encode();
        if (bytes.empty()) return failure(EFBIG);
        if (bytes == unsynced_) return {};
        return plan.add(Target{path + "/draft", id, std::nullopt}, bytes.size());
    }

    bool store(const Snapshot &snapshot, bool *installed = nullptr, std::string *detail = nullptr) {
        if (installed) *installed = false;
        if (!finish_removal()) return false;
        std::string path;
        file_version_t id{};
        if (!directory(path, id)) {
            if (detail) *detail = failure(errno ? errno : EACCES);
            return false;
        }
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
            if (installed) *installed = true;
            auto error = confirm_sync(file_);
            if (detail) *detail = error;
            if (!error.empty()) return false;
            unsynced_.clear();
            return true;
        }
        bool published;
        auto error = save_sheet(file_, bytes, published, &lease_);
        if (detail) *detail = error;
        bool ok = error.empty();
        if (installed) *installed = published;
        if (ok) unsynced_.clear();
        else if (published) unsynced_ = std::move(bytes);
        return ok;
    }

    // Automatic cleanup of a live checkpoint. Manual removal goes through
    // DraftArchive so it can be undone without reopening the worksheet.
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
