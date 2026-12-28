#pragma once

#include "DocumentSearch.hpp"
#include "SearchProfileJournal.hpp"
#include <SzpontUI/Core/Utf8.hpp>
#include <charconv>

namespace SzpontDesktop {

class SavedDocumentSearches {
public:
    using Translate = const char *(*)(const char *, const char *);
    // Runtime only: a saved expression must survive changes of day and zone.
    struct Calendar {
        std::string zone;
        std::optional<time_t> midnight, next_midnight;
        bool current() const;
    };
    struct Entry {
        std::string name, query;
        DocumentScope scope{};
        DocumentKind kind{};
        std::string location;
        file_version_t directory{};
        // Preserve units and calendar expressions, not resolved timestamps.
        std::string minimum, maximum, from, to;
        unsigned long revision{};

        const char *parse_ranges(DocumentFilters &filters, Translate translate =
            [](const char *en, const char *) { return en; }, Calendar *calendar = nullptr) const;
        bool location_current() const {
            if (location.empty()) return true;
            char resolved[PATH_MAX];
            struct stat st{};
            file_version_t now{};
            return realpath(location.c_str(), resolved) && location == resolved &&
                   !lstat(location.c_str(), &st) && S_ISDIR(st.st_mode) &&
                   !access(location.c_str(), R_OK | X_OK) && !szpont_lversion(location.c_str(), &now) &&
                   DocumentLaunch::same_object(directory, now);
        }
        bool valid() const {
            DocumentFilters filters{scope, kind, location};
            if (!text(name, 96) || search_key(name).empty() || !text(query, 512) ||
                !text(minimum, 32) || !text(maximum, 32) || !text(from, 32) || !text(to, 32) ||
                parse_ranges(filters) || (search_key(query).empty() &&
                (kind == DocumentKind::Content || !filters.has_range()))) return false;
            if (location.empty()) return !directory.filesystem && !directory.inode && !directory.generation;
            return directory.filesystem && text(location, 255) && location.front() == '/' &&
                   location.back() != '/' && location.find("/.") == location.npos &&
                   location.find("//") == location.npos && (location + '/').find("/Trash/") == location.npos;
        }
    };

    enum class Edit { Create, Update, Rename, Remove, Import, Restore };
    struct Revision { Edit action; Entry entry; };
    using History = std::vector<Revision>;
    static constexpr size_t history_limit = 64;
    const History &history() const { return history_; }
    using Save = SzpontUI::ProfileSave;
    using List = std::vector<Entry>;
    static constexpr size_t limit = 32;
    static bool duplicate(const List &list, const std::string &name) {
        auto key = search_key(name);
        return std::any_of(list.begin(), list.end(), [&](const Entry &e) { return search_key(e.name) == key; });
    }
    file_version_t version() const { return loaded_version_; }
    const List &entries() const { return entries_; }
    bool temporary() const { return temporary_; }

    bool pending() const { return unresolved_; }
    bool can_discard() const { return intent_.has_value(); }
    Save refresh(bool discard = false) {
        if (temporary_) return Save::Saved;
        return transact(discard, {});
    }

    Save edit(Edit action, int index, Entry value) {
        if (action == Edit::Import || action == Edit::Restore) return Save::Failed;
        if ((action == Edit::Rename || action == Edit::Remove) &&
            (index < 0 || size_t(index) >= entries_.size())) return Save::Conflict;
        unsigned long revision{};
        auto prepare = [&](List &current) {
            // Replay just this operation against the locked snapshot. A fresh
            // token also distinguishes a deleted and recreated name.
            if (action != Edit::Create) {
                // Updates carry the revision restored into the editor, independent
                // of list refreshes or selection changes while editing.
                const auto &base = action == Edit::Update ? value : entries_[index];
                auto found = std::find_if(current.begin(), current.end(), [&](const Entry &e) {
                    return e.name == base.name && e.revision == base.revision;
                });
                if (found == current.end()) return Save::Conflict;
                revision = found->revision;
                if (action == Edit::Rename) {
                    auto name = std::move(value.name);
                    value = *found;
                    value.name = std::move(name);
                }
                current.erase(found);
            }
            if (action != Edit::Remove) {
                if (current.size() >= limit || !value.valid()) return Save::Failed;
                if (action != Edit::Rename && !value.location_current()) return Save::Failed;
                if (duplicate(current, value.name)) return Save::Conflict;
                if (getentropy(&value.revision, sizeof(value.revision)) || !value.revision) return Save::Failed;
                revision = value.revision;
                current.push_back(std::move(value));
            }
            return Save::Saved;
        };
        if (temporary_) {
            auto copy = entries_;
            auto result = prepare(copy);
            if (result == Save::Saved) entries_ = std::move(copy);
            return result;
        }
        auto plan = [&](List &next, SearchProfileJournal::Intent &intent) {
            auto result = prepare(next);
            if (result != Save::Saved) return result;
            intent.action = uint64_t(action);
            intent.revision = revision;
            return Save::Saved;
        };
        auto result = transact(false, plan);
        // Lock/read failures can precede creation of the sidecar. Retain the
        // click against the last verified snapshot, never a future refresh.
        if (unresolved_ && !intent_ && loaded_parent_.filesystem) {
            List next = entries_;
            Journal::Intent fallback{loaded_parent_, loaded_version_, 0, 0, {}};
            if (plan(next, fallback) == Save::Saved) {
                fallback.data = replacement(entries_, next, action);
                intent_ = std::move(fallback);
            }
        }
        return result;
    }

    Save import_selected(List batch, file_version_t preview, std::vector<unsigned long> replace = {},
                         bool restoring = false) {
        if (temporary_ || pending() || batch.empty()) return Save::Failed;
        return transact(false, [&](List &next, SearchProfileJournal::Intent &plan) {
            if (batch.size() > limit || (!replace.empty() && replace.size() != batch.size())) return Save::Failed;
            auto roots = DocumentSearch::account_roots();
            for (size_t i = 0; i < batch.size(); ++i) {
                auto &e = batch[i];
                if (restoring) {
                    auto old = std::find_if(history_.begin(), history_.end(), [&](const Revision &r) {
                        return r.entry.revision == e.revision;
                    });
                    if (old == history_.end()) return Save::Conflict;
                    // Only the name and an explicitly remapped folder are editable.
                    auto original = old->entry;
                    original.name = e.name;
                    if (!original.location.empty()) {
                        if (e.location.empty()) return Save::Failed;
                        original.location = e.location;
                        original.directory = e.directory;
                    }
                    e = std::move(original);
                }
                auto expected = replace.empty() ? 0 : replace[i];
                if (expected) {
                    auto found = std::find_if(next.begin(), next.end(), [&](const Entry &active) {
                        return active.revision == expected && search_key(active.name) == search_key(e.name);
                    });
                    if (found == next.end()) return Save::Conflict;
                    next.erase(found);
                }
                if (duplicate(next, e.name)) return Save::Conflict;
                if (next.size() >= limit) return Save::Failed;
                if (!e.valid() || !e.location_current() ||
                    (!e.location.empty() && !roots.includes(e.scope, e.location)) ||
                    getentropy(&e.revision, sizeof(e.revision)) || !e.revision) return Save::Failed;
                next.push_back(std::move(e));
            }
            plan.action = uint64_t(restoring ? Edit::Restore : Edit::Import);
            plan.revision = next.back().revision;
            return Save::Saved;
        }, &preview);
    }

private:
    List entries_;
    History history_;
    using Journal = SearchProfileJournal;
    std::optional<Journal::Intent> intent_;
    file_version_t loaded_parent_{}, loaded_version_{};
    bool unresolved_{}, recorded_{};
    const uid_t uid_ = geteuid();
    const std::string profile_ = "launcher-searches-" + std::to_string(uid_);
    const std::string directory_ = SzpontUI::ProfileIO::profile_directory();
    const bool temporary_ = getenv("SZPONT_SYSTEM_ONLY") && std::string_view(getenv("SZPONT_SYSTEM_ONLY")) == "1";

    bool attached() const {
        const char *home = getenv("HOME");
        if (geteuid() != uid_ || !home || *home != '/' || directory_.find(std::string(home) + '/') != 0 ||
            directory_.find("/../") != directory_.npos || directory_ != SzpontUI::ProfileIO::profile_directory())
            return false;
        for (size_t end = std::string_view(home).size();; end = directory_.find('/', end + 1)) {
            struct stat st{};
            if (lstat(directory_.substr(0, end).c_str(), &st)) return errno == ENOENT && end != std::string_view(home).size();
            if (!S_ISDIR(st.st_mode) || st.st_uid != uid_) return false;
            if (end == directory_.npos) return true;
        }
    }

    static bool text(const std::string &s, size_t max) {
        return s.size() <= max && SzpontUI::Utf8::valid(s) &&
               std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == 127; });
    }

public:
    static std::string encode(const List &entries) {
        std::string data = "v1\n";
        for (const auto &e : entries) {
            for (auto n : {e.revision, static_cast<unsigned long>(e.scope), static_cast<unsigned long>(e.kind),
                           e.directory.filesystem, e.directory.inode, e.directory.generation})
                data += std::to_string(n) + '\t';
            for (const auto *s : {&e.name, &e.query, &e.location, &e.minimum, &e.maximum, &e.from})
                data += *s + '\t';
            data += e.to + '\n';
        }
        return data;
    }

    static bool load(int fd, std::string &data) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
            (st.st_mode & 0077) || st.st_size < 3 || st.st_size > off_t(Journal::max_bytes)) return false;
        data.resize(st.st_size);
        return Journal::read_bytes(fd, data.data(), data.size());
    }

    static bool decode(const std::string &data, List &list) {
        if (data.compare(0, 3, "v1\n")) return false;
        std::string_view rest(data.data() + 3, data.size() - 3);
        while (!rest.empty()) {
            auto end = rest.find('\n');
            if (list.size() == limit || end == rest.npos) return false;
            auto row = rest.substr(0, end);
            rest.remove_prefix(end + 1);
            auto number = [&](auto &out) {
                auto [p, ec] = std::from_chars(row.data(), row.data() + row.size(), out);
                if (ec != std::errc{} || p == row.data() + row.size() || *p != '\t') return false;
                row.remove_prefix(p - row.data() + 1);
                return true;
            };
            Entry e;
            unsigned scope, kind;
            if (!number(e.revision) || !e.revision || !number(scope) || scope > unsigned(DocumentScope::Bookmarks) ||
                !number(kind) || kind > unsigned(DocumentKind::Content) || !number(e.directory.filesystem) ||
                !number(e.directory.inode) || !number(e.directory.generation)) return false;
            e.scope = DocumentScope(scope);
            e.kind = DocumentKind(kind);
            for (auto *part : {&e.name, &e.query, &e.location, &e.minimum, &e.maximum, &e.from}) {
                auto tab = row.find('\t');
                if (tab == row.npos) return false;
                *part = row.substr(0, tab);
                row.remove_prefix(tab + 1);
            }
            e.to = row;
            if (!e.valid() || duplicate(list, e.name)) return false;
            list.push_back(std::move(e));
        }
        return true;
    }

private:
    // The v2 envelope keeps the v1 catalog codec. Each historical row is
    // independent: multiple revisions can legitimately share a name.
    std::string replacement(const List &before, const List &after, Edit action) const {
        std::string data = "v2\n" + encode(after) + "history\n";
        size_t count = 0;
        auto append = [&](Edit reason, const Entry &e) {
            if (count++ < history_limit)
                data += std::to_string(unsigned(reason)) + '\t' + encode({e}).substr(3);
        };
        for (const auto &e : before)
            if (std::none_of(after.begin(), after.end(), [&](const Entry &n) { return n.revision == e.revision; }))
                append(action, e);
        for (const auto &r : history_) append(r.action, r.entry);
        return data;
    }

    static bool decode_profile(const std::string &data, List &active, History &history) {
        if (data.compare(0, 3, "v2\n")) return decode(data, active);
        auto split = data.find("\nhistory\n", 3);
        if (split == data.npos || !decode(data.substr(3, split - 2), active)) return false;
        for (size_t pos = split + 9; pos < data.size();) {
            auto end = data.find('\n', pos);
            List row;
            if (history.size() >= history_limit || end == data.npos || end < pos + 3 ||
                data[pos] < '1' || data[pos] > '5' || data[pos + 1] != '\t' ||
                !decode("v1\n" + data.substr(pos + 2, end - pos - 1), row) || row.size() != 1) return false;
            history.push_back({Edit(data[pos] - '0'), std::move(row.front())});
            pos = end + 1;
        }
        return true;
    }

    Save transact(bool discard, const std::function<Save(List &, Journal::Intent &)> &edit,
                  const file_version_t *preview = nullptr) {
        using namespace SzpontUI;
        const bool retry = unresolved_;
        unresolved_ = true;
        ProfileIO::ProfileFile file(profile_);
        file_version_t parent{}, current{};
        if (!attached() || file.open_locked(true) != ProfileRead::Loaded || !attached() ||
            szpont_lversion(directory_.c_str(), &parent) || !parent.filesystem) return Save::Indeterminate;
        const std::string path = directory_ + '/' + profile_ + ".conf";
        auto stable = [&] {
            file_version_t now{};
            return attached() && !szpont_lversion(directory_.c_str(), &now) && DocumentLaunch::same_object(parent, now);
        };
        Journal journal(directory_, profile_);
        Journal::Intent disk;
        auto state = journal.load(disk);
        if ((state != ProfileRead::Loaded && state != ProfileRead::Missing) || !stable()) return Save::Indeterminate;
        bool present = state == ProfileRead::Loaded;
        std::string data;
        List snapshot;
        History previous;
        auto read = file.snapshot([&](int fd, const std::string &name) {
            return name == path && !fversion(fd, &current) && load(fd, data) && decode_profile(data, snapshot, previous);
        });
        if (read != ProfileRead::Loaded && read != ProfileRead::Missing) return Save::Indeterminate;
        history_ = std::move(previous);
        // Import and restore require the exact catalog reviewed by the user.
        // Leave another session's pending publication to normal recovery.
        if (preview && (present || !Journal::same(*preview, current))) {
            entries_ = std::move(snapshot);
            loaded_version_ = current;
            unresolved_ = present;
            return Save::Conflict;
        }
        // Keep the selection's old revision until prepare() has compared it
        // with the locked snapshot. Never apply a new click to a prior intent.
        if (present) {
            bool matches = intent_ && Journal::same(intent_->parent, disk.parent) &&
                Journal::same(intent_->base, disk.base) && intent_->revision == disk.revision &&
                intent_->action == disk.action && intent_->data == disk.data;
            if (!matches && intent_ && !recorded_) {
                // A different writer acquired the journal while our draft
                // was only in memory. Discard must not remove their record.
                if (discard) intent_.reset();
                return Save::Conflict;
            }
            if (discard && !matches) return Save::Conflict;
            intent_ = std::move(disk);
            recorded_ = true;
        } else if (recorded_) {
            // Another session retired it, or our unlink succeeded but fsync failed.
            intent_.reset();
            recorded_ = false;
        }
        bool fresh = edit && !intent_ && !retry;
        if (fresh && loaded_parent_.filesystem && !DocumentLaunch::same_object(loaded_parent_, parent))
            return Save::Conflict;
        loaded_parent_ = parent;
        loaded_version_ = current;
        if (fresh) {
            List next = snapshot;
            Journal::Intent prepared{parent, current, 0, 0, {}};
            auto result = edit(next, prepared);
            if (result != Save::Saved) {
                entries_ = std::move(snapshot);
                unresolved_ = false;
                return result;
            }
            prepared.data = replacement(snapshot, next, Edit(prepared.action));
            intent_ = std::move(prepared);
        }
        entries_ = std::move(snapshot);
        if (intent_ && !DocumentLaunch::same_object(intent_->parent, parent) && (!discard || present))
            return Save::Conflict;
        if (!stable()) return Save::Indeterminate;
        if (intent_ && !discard && data != intent_->data) {
            const auto &plan = *intent_;
            if (!Journal::same(current, plan.base)) return Save::Conflict;
            List next;
            History next_history;
            if (!decode_profile(plan.data, next, next_history) || (plan.action != uint64_t(Edit::Remove) &&
                (next.empty() || next.back().revision != plan.revision))) return Save::Indeterminate;
            if (plan.action == uint64_t(Edit::Create) && next.size() <= entries_.size()) return Save::Indeterminate;
            if (!present) {
                auto result = journal.prepare(plan);
                if (result != Save::Saved) return result == Save::PublishedUnsynced ? Save::Indeterminate : result;
                recorded_ = present = true;
            } else if (!sync_parent_directory(path)) return Save::Indeterminate;
            std::string error;
            auto result = file.publish([&](FILE *out) {
                return fwrite(plan.data.data(), plan.data.size(), 1, out) == 1;
            }, [&](const std::string &name, int) {
                if (name != path || !stable() || !journal.present()) return false;
                if (plan.action == uint64_t(Edit::Import) || plan.action == uint64_t(Edit::Restore)) {
                    auto roots = DocumentSearch::account_roots();
                    for (const auto &e : next) {
                        if (std::any_of(entries_.begin(), entries_.end(), [&](const Entry &old) {
                            return old.revision == e.revision;
                        })) continue;
                        if (!e.location_current() || (!e.location.empty() && !roots.includes(e.scope, e.location)))
                            return false;
                    }
                    return true;
                }
                if (plan.action == uint64_t(Edit::Create)) {
                    auto first = next.begin() + entries_.size();
                    if (!std::all_of(first, next.end(), [](const Entry &e) { return e.location_current(); })) return false;
                    if ((preview || !fresh) && std::any_of(first, next.end(), [](const Entry &e) {
                            return !e.location.empty();
                        })) {
                        auto roots = DocumentSearch::account_roots();
                        for (; first != next.end(); ++first)
                            if (!first->location.empty() && !roots.includes(first->scope, first->location)) return false;
                    }
                    return true;
                }
                return plan.action != uint64_t(Edit::Update) || next.back().location_current();
            }, error, [&](int fd, const std::string &) {
                std::string actual;
                return load(fd, actual) && actual == plan.data && !fversion(fd, &current);
            });
            if (result == Save::Saved || result == Save::PublishedUnsynced) {
                entries_ = std::move(next);
                history_ = std::move(next_history);
                loaded_version_ = current;
            }
            if (result != Save::Saved) return result;
        } else if ((present || retry) && !sync_parent_directory(path)) return Save::PublishedUnsynced;
        if (present && !discard) {
            file_version_t now{};
            if (szpont_lversion(path.c_str(), &now) || !Journal::same(current, now)) return Save::Conflict;
        }
        if (!stable() || (present && !journal.retire())) return Save::Indeterminate;
        intent_.reset();
        recorded_ = unresolved_ = false;
        return edit && !fresh ? Save::Conflict : Save::Saved;
    }
};

} // namespace SzpontDesktop
