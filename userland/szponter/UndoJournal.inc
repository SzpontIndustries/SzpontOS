// Included beside the private Receipt and Tree types in FileOperations.cpp.
// Only small descriptions cross the worker boundary. Never rebuild a receipt
// by inspecting the current occupant of a path.
struct UndoGroup {
    unsigned long id{}, revision{};
    std::vector<TrashItem> trash;
    Receipts transfers;

    HistoryEntry describe() const {
        std::string label;
        if (!trash.empty()) label = tr("Trash: ", "Kosz: ") + trash.front().target.original;
        else {
            auto &r = *transfers.front();
            label = transfers.back()->published.empty() ? tr("Merge: ", "Scalanie: ") + transfers.back()->original :
                    r.independent.filesystem ? tr("Split: ", "Rozdzielenie: ") + r.published + " ← " + r.original :
                    r.repair.version.filesystem ? (transfers.size() > 1 ? tr("Repair links: ", "Naprawa dowiązań: ") : tr("Repair link: ", "Naprawa dowiązania: ")) + r.published :
                    r.original.empty() ? tr("Copy: ", "Kopiowanie: ") + r.published : tr("Move: ", "Przenoszenie: ") + r.original + " → " + r.published;
        }
        return {id, revision, trash.size() + transfers.size(), std::move(label)};
    }
};

constexpr size_t journal_limit = 8 * 1024 * 1024, group_limit = 32;

// SZU1: length-prefixed strings and LP64 scalar fields, no struct padding,
// pointers or raw stat images. Check the envelope before allocating trees.
unsigned long checksum(const std::string &data) {
    unsigned long value = 14695981039346656037UL;
    for (unsigned char c : data) value = (value ^ c) * 1099511628211UL;
    return value;
}

struct Archive {
    std::string &bytes;
    bool reading;
    size_t pos{4};
    size_t limit{journal_limit};
    bool mutation_intents{true};

    template<class T> bool number(T &value) {
        if (reading) {
            if (bytes.size() - pos < sizeof(T)) return false;
            memcpy(&value, bytes.data() + pos, sizeof(T));
            pos += sizeof(T);
        } else {
            if (bytes.size() + sizeof(T) > limit) return false;
            bytes.append(reinterpret_cast<const char *>(&value), sizeof(T));
        }
        return true;
    }

    bool text(std::string &s, size_t limit = path_limit) {
        size_t n = s.size();
        if (!number(n) || n > limit) return false;
        if (reading) {
            if (n > bytes.size() - pos) return false;
            s.assign(bytes, pos, n);
            pos += n;
        } else bytes += s;
        return s.find('\0') == std::string::npos;
    }

    bool path(std::string &s, bool optional = false) {
        if (!text(s)) return false;
        if (s.empty()) return optional;
        std::string checked;
        return fits(s) && decode_path(encode_path(s), checked);
    }

    bool version(file_version_t &v, bool optional = false) {
        return number(v.filesystem) && number(v.inode) && number(v.generation) && number(v.changes) &&
               (optional || v.filesystem);
    }

    bool trash_item(TrashItem &item) {
        auto &target = item.target;
        if (!path(item.source.path) || !version(item.source.version) || !path(target.original) ||
            !version(target.metadata) || !version(target.ancestor.version) || !version(item.files) || !version(item.info))
            return false;
        if (reading) target.ancestor.path = parent_of(target.original);
        return target.ancestor.path == parent_of(target.original);
    }

    bool tree(Receipt &r, bool plan = false) {
        size_t n = r.tree.size();
        if (!number(n) || n > 65536 || (!n != r.published.empty())) return false;
        for (size_t i = 0; i < n; ++i) {
            if (reading) r.tree.emplace_back();
            auto &e = r.tree[i];
            auto &st = e.st;
            if (!path(e.suffix, !i) || (!i && !e.suffix.empty()) || !text(e.link, 4096) ||
                !number(e.parent) || !number(e.first) || !number(e.staged_owner) ||
                e.parent > i || e.first > i || e.staged_owner > i ||
                !number(st.st_mode) || !number(st.st_nlink) || !number(st.st_size) || st.st_size < 0 ||
                !number(st.st_atim.tv_sec) || !number(st.st_atim.tv_nsec) ||
                !number(st.st_mtim.tv_sec) || !number(st.st_mtim.tv_nsec) ||
                !version(e.source) || !version(e.staged, !r.retained || e.staged_owner != i) || !path(e.merged_suffix, true) ||
                (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) ||
                !fits(r.published + e.suffix)) return false;
            if (plan && !number(st.st_blocks)) return false;
            if (i && (e.parent >= i || !S_ISDIR(r.tree[e.parent].st.st_mode) ||
                e.suffix.substr(0, e.suffix.find_last_of('/')) != r.tree[e.parent].suffix)) return false;
        }
        return true;
    }

    bool group(UndoGroup &g) {
        size_t trash = g.trash.size(), count = g.transfers.size();
        if (!number(g.id) || !g.id || !number(g.revision) || !g.revision || !number(trash) || !number(count) ||
            bool(trash) == bool(count) || trash > 32768 || count > 32768) return false;
        for (size_t i = 0; i < trash; ++i) {
            if (reading) g.trash.emplace_back();
            if (!trash_item(g.trash[i])) return false;
        }
        // Parents are consumed first (reverse order). After a partial undo a
        // recreated parent is no longer pending: fold its identity into the child.
        std::map<const Receipt *, size_t> indices;
        if (reading) g.transfers.resize(count);
        else for (size_t i = 0; i < count; ++i) indices.emplace(g.transfers[i].get(), i);
        for (size_t i = count; i-- > 0;) {
            if (reading) g.transfers[i] = std::make_shared<Receipt>();
            auto &r = *g.transfers[i];
            // 0/1 are the original transfer flags. Tag 2 carries a standalone
            // link receipt instead of a transfer tree; old readers fail closed.
            size_t container = count, retained = r.empty_container ? 4 : r.independent.filesystem ? 3 : r.repair.version.filesystem ? 2 : r.retained;
            auto parent = r.original_parent;
            if (r.container) {
                if (r.container->recreated.filesystem) parent = r.container->recreated;
                else if (auto it = indices.find(r.container.get()); it != indices.end()) container = it->second;
                else return false;
            }
            if (!path(r.published, true) || !path(r.original, true) || (r.published.empty() && r.original.empty()) ||
                !version(r.parent, r.published.empty()) || !version(parent, r.original.empty()) ||
                !number(r.folder_mode) || (r.folder_mode & ~0777) || !number(retained) || retained > 4 ||
                !number(container) || container <= i || container > count) return false;
            if (i + 1 < count && (retained == 2) != bool(g.transfers.back()->repair.version.filesystem)) return false;
            if (retained == 3) {
                r.original_parent = parent;
                return count == 1 && !r.original.empty() && !r.published.empty() && r.original != r.published &&
                       version(r.independent) && version(r.shared) && r.independent.filesystem == r.shared.filesystem &&
                       !same_object(r.independent, r.shared);
            }
            if (retained == 2) {
                auto &link = r.repair;
                if (container != count || r.published.empty() || !r.original.empty() || !version(link.version) ||
                    !text(link.before) || link.before.empty() || !text(link.after) || link.after.empty()) return false;
                continue;
            }
            if (reading) {
                r.empty_container = retained == 4;
                r.retained = retained == 1;
                r.original_parent = parent;
                if (container != count) r.container = g.transfers[container];
            }
            if (container != count && (!r.container->published.empty() || parent_of(r.original) != r.container->original))
                return false;
            if (!tree(r)) return false;
            if (r.empty_container && (!r.original.empty() || r.tree.size() != 1 || !S_ISDIR(r.tree.front().st.st_mode))) return false;
        }
        return true;
    }
};

bool archive_transfer(Archive &, TransferLog &);

struct TrashLog {
    unsigned long id{}, revision{}, cookie{};
    unsigned restoring{};
    std::vector<TrashStep> steps;
    int error{};
    bool archive(Archive &a);
};

#include "ComparisonJournal.inc"

struct UndoJournal {
    std::shared_ptr<Comparison> comparison;
    TrashLog trash;
    TransferLog active{};
    std::string dir, path;
    int fd{-1};
    file_version_t base{}, directory{};
    std::vector<UndoGroup> groups;
    ~UndoJournal() { if (fd >= 0) close(fd); }

    bool decode(std::string &data) {
        unsigned long sum;
        const bool has_trash = !data.compare(0, 4, "SZU4") || !data.compare(0, 4, "SZU7");
        const bool legacy_sync = !data.compare(0, 4, "SZU5");
        const bool syncing = legacy_sync || !data.compare(0, 4, "SZU6");
        const bool latest = syncing || !data.compare(0, 4, "SZU3");
        const bool pending = latest || !data.compare(0, 4, "SZU2");
        if (data.size() < 20 || (!pending && !has_trash && data.compare(0, 4, "SZU1"))) return false;
        memcpy(&sum, data.data() + data.size() - sizeof(sum), sizeof(sum));
        data.resize(data.size() - sizeof(sum));
        if (sum != checksum(data)) return false;
        Archive in{data, true};
        in.mutation_intents = latest;
        size_t n{};
        if (!in.number(n) || n > group_limit) return false;
        std::set<unsigned long> ids;
        groups.resize(n);
        for (auto &g : groups) if (!in.group(g) || !ids.insert(g.id).second) return false;
        active.owner = this;
        unsigned copying = pending;
        if (syncing && (!in.number(copying) || copying > 1)) return false;
        if (copying && (!archive_transfer(in, active) || ids.count(active.id))) return false;
        if (syncing) {
            comparison = std::make_shared<Comparison>();
            if (!archive_comparison(in, *comparison, active, dir, legacy_sync)) return false;
            comparison->checkpoint = base;
        }
        if (has_trash && !trash.archive(in)) return false;
        return in.pos == data.size();
    }

    Result load(bool allow_trash = false) {
        active.owner = this;
        const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
        if (state && *state == '/') dir = state;
        else if (home && *home == '/') {
            dir = home;
            while (!dir.empty() && dir.back() == '/') dir.pop_back();
            dir += "/.local/state";
        } else return fail(EINVAL, tr("missing state directory", "brak katalogu stanu"));
        while (!dir.empty() && dir.back() == '/') dir.pop_back();
        dir += "/szponter";
        path = dir + "/undo";
        Source folder;
        auto r = directories(dir, folder, dir, true);
        if (!r.ok) return r;
        directory = folder.version;
        fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return fail(errno, tr("open state directory", "otwarcie katalogu stanu"));
        // The directory survives atomic file replacement. Never wait behind a
        // second window that may itself be waiting for a conflict decision.
        if (flock(fd, LOCK_EX | LOCK_NB)) return fail(errno, tr("undo history busy; retry", "historia cofania zajęta; ponów"));
        r = check(dir, directory, fd);
        if (!r.ok) return r;
        int input = openat(fd, "undo", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (input < 0) return errno == ENOENT ? ok() : fail(errno, tr("open undo history", "otwarcie historii cofania"));
        struct stat st{};
        if (fstat(input, &st) || fversion(input, &base)) r = fail(errno, tr("inspect undo history", "kontrola historii cofania"));
        else if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077) ||
                 st.st_size < 0 || size_t(st.st_size) > 3 * journal_limit) r = fail(EINVAL, tr("unsafe or oversized undo history", "niebezpieczna lub zbyt duża historia cofania"));
        std::string bytes;
        if (r.ok) bytes.resize(st.st_size);
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = retry([&] { return read(input, bytes.data() + pos, bytes.size() - pos); });
            if (n <= 0) { r = fail(n ? errno : EIO, tr("read undo history", "odczyt historii cofania")); break; }
            pos += n;
        }
        if (r.ok) r = check(path, base, input);
        finish(input, r);
        if (r.ok) r = check(path, base);
        if (r.ok && !decode(bytes)) r = fail(EINVAL, tr("corrupt undo history; file preserved", "historia cofania uszkodzona; zachowano plik"));
        if (r.ok && trash.id && !allow_trash) return fail(EBUSY, tr("Review pending Trash operation first", "Najpierw sprawdź oczekującą operację kosza"));
        if (r.ok && comparison && !allow_trash) return fail(EBUSY, tr("Check sync in history", "Sprawdź synchronizację w historii"));
        return r;
    }

    Result save() {
        // Evict whole oldest operations, never a subset of a receipt tree.
        std::vector<std::string> records;
        size_t size = 4 + sizeof(size_t) + sizeof(unsigned long);
        for (auto it = groups.rbegin(); it != groups.rend(); ++it) {
            std::string record;
            Archive writer{record, false};
            if (!writer.group(*it)) return fail(EFBIG, tr("cannot encode undo history", "nie można zakodować historii cofania"));
            if (size + record.size() > journal_limit) {
                if (records.empty()) return fail(EFBIG, tr("operation too large for undo history", "operacja zbyt duża dla historii cofania"));
                break;
            }
            size += record.size();
            records.push_back(std::move(record));
        }
        groups.erase(groups.begin(), groups.end() - records.size());
        std::string bytes = comparison ? "SZU6" : trash.id ? "SZU7" : active.id ? "SZU3" : "SZU1";
        bytes.reserve(size);
        Archive out{bytes, false};
        size_t count = groups.size();
        out.number(count);
        for (auto it = records.rbegin(); it != records.rend(); ++it) bytes += *it;
        if (comparison) {
            unsigned copying = active.id != 0;
            out.limit = 2 * journal_limit;
            if (trash.id || !out.number(copying) || (copying && !archive_transfer(out, active)))
                return fail(EFBIG, tr("Sync transfer", "Transfer synchronizacji"));
            out.limit = 3 * journal_limit;
            if (!archive_comparison(out, *comparison, active, dir)) return fail(EINVAL, tr("Sync plan", "Plan synchronizacji"));
        } else if (trash.id) {
            out.limit = bytes.size() + journal_limit;
            if (active.id || !trash.archive(out)) return fail(EFBIG, tr("cannot encode Trash operation", "nie można zakodować operacji kosza"));
        } else if (active.id) {
            out.limit = bytes.size() + journal_limit;
            if (!archive_transfer(out, active)) return fail(EFBIG, tr("cannot encode active transfer", "nie można zakodować aktywnego transferu"));
        }
        auto sum = checksum(bytes);
        if (!out.number(sum)) return fail(EFBIG, tr("undo history too large", "historia cofania zbyt duża"));
        unsigned long nonce;
        if (getentropy(&nonce, sizeof(nonce))) return fail(errno, tr("undo staging name", "nazwa tymczasowa cofania"));
        auto name = ".undo-" + std::to_string(nonce);
        auto temp = dir + "/" + name;
        int output = openat(fd, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (output < 0) return fail(errno, tr("stage undo history", "przygotowanie historii cofania"));
        auto r = ok();
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = retry([&] { return write(output, bytes.data() + pos, bytes.size() - pos); });
            if (n <= 0) { r = fail(n ? errno : EIO, tr("write undo history", "zapis historii cofania")); break; }
            pos += n;
        }
        flush(output, r);
        file_version_t staged{};
        if (fversion(output, &staged) && r.ok) r = fail(errno, tr("identify undo history", "identyfikacja historii cofania"));
        finish(output, r);
        for (int pass = 0; r.ok && pass < 8; ++pass) {
            auto epoch = szpont_tree_epoch();
            Source current;
            r = directories(dir, current, dir);
            if (r.ok && !same_object(directory, current.version)) r = fail(EAGAIN, tr("state directory replaced", "katalog stanu podmieniony"));
            if (!r.ok || !szpont_publish_sibling(temp.c_str(), path.c_str(), &staged, base.filesystem ? &base : nullptr,
                                                 &current.version, epoch)) break;
            int error = errno;
            if (pass == 7 || error != EAGAIN || epoch == szpont_tree_epoch()) r = fail(error, tr("publish undo history", "publikacja historii cofania"));
        }
        if (!r.ok) {
            if (staged.filesystem) szpont_publish_file(temp.c_str(), nullptr, 0, &staged, nullptr);
            return r;
        }
        base = staged;
        flush(fd, r);
        return r;
    }
};

#include "TransferJournal.inc"
#include "TrashJournal.inc"
#include "LinkRepair.inc"
#include "HardLinks.inc"

Result dispatch_journal(Progress &, Request &);
Result review_comparison(UndoJournal &);

Result journaled(Progress &p, Request &request) {
    const auto op = request.operation;
    if (op == Operation::FindLinks) return HardLinkScan{p, request}.run();
    if (op == Operation::PreviewLinks) return LinkScan{p, request}.run();
    const bool transfer = op == Operation::Copy || op == Operation::Move || op == Operation::Duplicate;
    const bool recovery = op == Operation::Resume || op == Operation::Discard || op == Operation::Rollback;
    if (op != Operation::History && op != Operation::Forget && op != Operation::Undo &&
        op != Operation::ResumeTrash && op != Operation::StopTrash && op != Operation::OpenTrash &&
        !transfer && !recovery && op != Operation::Rename && op != Operation::SplitLink && op != Operation::ClipboardDocument &&
        op != Operation::RepairLink && op != Operation::RepairLinks && op != Operation::CreateLink && op != Operation::Trash && op != Operation::Restore && op != Operation::Empty && op != Operation::Purge)
        return execute(p, request);

    UndoJournal journal;
    auto result = journal.load(true);
    if (!result.ok) {
        result.detail = tr("Undo history: ", "Historia cofania: ") + result.detail;
        return result;
    }
    auto &groups = journal.groups;
    auto describe = [&] {
        result.history_loaded = true;
        result.history.clear();
        for (auto &g : groups) result.history.push_back(g.describe());
    };
    if (journal.comparison) {
        if (op == Operation::OpenTrash) return execute(p, request);
        if (op != Operation::History) return fail(EBUSY, tr("Check sync in history first", "Najpierw sprawdź synchronizację w historii"));
        result = review_comparison(journal);
        describe();
        return result;
    }
    if (journal.trash.id || op == Operation::ResumeTrash || op == Operation::StopTrash) {
        result = trash_journal(p, request, journal);
        if (!journal.trash.error) describe();
        return result;
    }
    if (op == Operation::OpenTrash) return execute(p, request);
    if (op == Operation::History) {
        struct stat st{};
        if (!fstatat(journal.fd, "rename", &st, AT_SYMLINK_NOFOLLOW) || errno != ENOENT) {
            // Rename recovery owns its own lock and revalidates the manifest.
            close(journal.fd);
            journal.fd = -1;
            return dispatch_journal(p, request);
        }
    }
    if (journal.active.id || transfer || recovery) {
        const bool starting = !journal.active.id && op == Operation::Move && request.resume.empty();
        const bool resuming = journal.active.id && journal.active.id == request.history_entry.id &&
            (op == Operation::Resume || !request.resume.empty()) && journal.active.operation == Operation::Move;
        result = transfer_journal(p, request, journal);
        if ((starting || resuming) && journal.active.revision) result.pending_move = journal.active.id;
        if ((starting || resuming) && !journal.active.error) {
            for (const auto &item : journal.active.items)
                if (item.plan->continuation && item.plan->steps.empty() && item.plan->tree.front().staged.filesystem)
                    result.retained_folders.push_back(item.source);
                else if (!item.removing && item.plan->local_merge(true) && item.plan->has_publications())
                    result.retained_folders.push_back(item.source);
        }
        // Reconciliation and resumed source removal can finish without
        // executing a transfer item, including after a late sync failure.
        if (resuming) for (const auto &item : journal.active.items)
            if (!item.plan->subset && item.removing && !item.remaining) result.published_paths.push_back(item.source.path);
        p.log = nullptr;
        if (!journal.active.error) describe();
        return result;
    }
    if (op == Operation::History) {
        describe();
        return result;
    }
    auto key = request.history_entry;
    auto selected = std::find_if(groups.begin(), groups.end(), [&](const auto &g) {
        return key.id == g.id && key.revision == g.revision;
    });
    bool undo = op == Operation::Undo, forget = op == Operation::Forget;
    if ((undo || forget) && selected == groups.end()) {
        result = fail(EAGAIN, tr("Undo history changed; reopen history", "Historia cofania zmieniona; otwórz ponownie"));
        describe();
        return result;
    }
    if (op == Operation::Trash || op == Operation::Restore || (undo && !selected->trash.empty())) {
        if (undo) request.items = selected->trash;
        result = trash_journal(p, request, journal);
        if (!journal.trash.error) describe();
        return result;
    }
    if (forget) {
        if (!p.commit()) return cancelled();
        groups.erase(selected);
        result.detail = tr("Undo entry removed.", "Usunięto wpis historii cofania.");
    } else if (undo && selected->transfers.front()->independent.filesystem) {
        auto &receipt = *selected->transfers.front();
        auto before = receipt.shared;
        result = change_hard_link(p, journal, receipt, 0);
        if (result.published) groups.erase(selected);
        else if (same(before, receipt.shared)) { describe(); return result; }
        else ++selected->revision;
    } else if (undo && selected->transfers.front()->repair.version.filesystem) {
        result = repair_group(p, journal, request, 0, &selected->transfers);
        if (!result.published) { describe(); return result; }
        if (selected->transfers.empty()) groups.erase(selected);
        else ++selected->revision;
    } else if (undo) {
        result = undo_group(p, selected->transfers);
        selected->transfers = std::move(result.receipts);
        if (selected->transfers.empty()) groups.erase(selected);
        else ++selected->revision;
    } else {
        if (getentropy(&key.id, sizeof(key.id)) || !key.id ||
            std::any_of(groups.begin(), groups.end(), [&](const auto &g) { return g.id == key.id; }))
            return fail(EIO, tr("undo identifier", "identyfikator cofania"));
        if (op == Operation::SplitLink) {
            Receipt receipt;
            receipt.published = request.source;
            receipt.parent = request.directory;
            receipt.original = request.keeper.path;
            receipt.original_parent = request.target_parent;
            receipt.shared = request.version;
            if (!same(request.version, request.keeper.version)) return fail(EAGAIN, tr("File versions differ", "Niezgodne wersje pliku"));
            result = change_hard_link(p, journal, receipt, key.id);
            describe();
            return result;
        }
        if (op == Operation::RepairLinks) {
            result = repair_group(p, journal, request, key.id, nullptr);
            describe();
            return result;
        }
        if (op == Operation::RepairLink) {
            Receipt receipt;
            receipt.published = request.source;
            receipt.parent = request.directory;
            receipt.repair = {request.version, request.previous_link, request.link_text};
            result = replace_link(p, journal, receipt, &request, key.id);
            describe();
            return result;
        }
        result = execute(p, request);
        bool changed = false;
        if (result.irreversible) { groups.clear(); changed = true; }
        if (op == Operation::Empty || op == Operation::Purge) {
            for (auto &g : groups) {
                auto &items = g.trash;
                auto end = std::remove_if(items.begin(), items.end(), [&](const auto &item) {
                    if (!same_object(item.files, request.directory)) return false;
                    return result.emptied.filesystem || ((result.partial || result.published) && expired(item));
                });
                if (end == items.end()) continue;
                items.erase(end, items.end());
                ++g.revision;
                changed = true;
            }
            groups.erase(std::remove_if(groups.begin(), groups.end(), [](const auto &g) {
                return g.trash.empty() && g.transfers.empty();
            }), groups.end());
        }
        if (!result.receipts.empty()) {
            if (groups.size() == group_limit) groups.erase(groups.begin());
            groups.push_back({key.id, key.revision + 1, {}, std::move(result.receipts)});
            changed = true;
        }
        if (!changed) { describe(); return result; }
    }
    p.phase = Phase::Syncing;
    auto saved = journal.save();
    if (!saved.ok) {
        result.ok = false;
        result.error = saved.error;
        result.detail = tr("Undo history not confirmed: ", "Historia cofania niepotwierdzona: ") + saved.detail + ". " + result.detail;
        result.report.push_back(result.detail);
    } else describe();
    return result;
}
