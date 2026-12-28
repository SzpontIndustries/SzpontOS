// SZU2 extends the SZU1 group list with one in-flight transaction. SZU3
// also records hard-link and directory metadata intents. The same
// directory lock and compare-and-publish cover checkpoints and promotion.
using LogItem = TransferLog::Item;
using LogStep = TransferPlan::Step;
using Cleanup = LogStep::Cleanup;

#include "TransferBranches.inc"
#include "ManifestTransfer.inc"

// An intent with an exact final name but no publication acknowledgement
// straddles rename. Only reconciliation may classify that outcome.
enum class PublicationState : unsigned { Before, Ambiguous, NeedsSync, Confirmed, Skipped };

PublicationState publication_state(const LogStep &s) {
    if (s.skipped) return PublicationState::Skipped;
    if (s.sync_failed) return PublicationState::NeedsSync;
    if (s.done) return PublicationState::Confirmed;
    return s.published_name.empty() ? PublicationState::Before : PublicationState::Ambiguous;
}

std::string branch_path(const LogItem &item, const LogStep &step) {
    auto path = item.target + item.plan->tree[step.index].suffix;
    if (!step.published_name.empty()) path.replace(path.find_last_of('/') + 1, std::string::npos, step.published_name);
    return path;
}

void index_copies(TransferLog &log, LogItem &item, const LogStep &s) {
    if ((log.operation == Operation::Move && !item.plan->subset && !item.plan->continuation) ||
        item.skipped || !s.done || s.temporary.empty()) return;
    auto &tree = item.plan->tree;
    const auto root = branch_path(item, s);
    for (size_t i = s.index; i < s.end; ++i) {
        auto &e = tree[i];
        if (!S_ISREG(e.st.st_mode) || e.st.st_nlink < 2 || same_object(e.source, e.staged)) continue;
        auto &copies = log.copies[{e.staged.filesystem, version_key(e.source)}];
        copies.push_back({&e, root + e.suffix.substr(tree[s.index].suffix.size())});
    }
}

bool archive_transfer(Archive &a, TransferLog &log) {
    // Tag 2 is a single exclusive project copy. Older readers reject it
    // rather than offering merge or replacement on recovery.
    // Tag 3 is an ordered pair of disjoint projections of one source.
    // The only repeated names are the shared ancestor directories.
    // Tag 4 keeps the original manifest intact and appends a linked projection.
    // Tag 5 pins a collection's two roots and its shared destination tree.
    size_t count = log.items.size(), batch = log.manifest ? 5 : log.split ? 4 : log.project ? 2 : count && log.items.front().plan->subset ? 3 : log.batch;
    unsigned op = static_cast<unsigned>(log.operation);
    if (!a.number(log.id) || !log.id || !a.number(log.revision) || !log.revision || !a.number(op) ||
        op > static_cast<unsigned>(Operation::Move) || !a.number(batch) || batch > 5 ||
        !a.number(count) || !count || count > 32768 || ((batch == 0 || batch == 2) && count != 1) ||
        (batch == 3 && (count != 2 || !a.mutation_intents || op == unsigned(Operation::Duplicate)))) return false;
    log.operation = static_cast<Operation>(op);
    if (batch == 4 && (!a.mutation_intents || op == unsigned(Operation::Duplicate) ||
        !a.number(log.split) || !log.split || log.split >= count)) return false;
    log.batch = batch == 1 || batch >= 3;
    log.project = batch == 2;
    if (batch == 5) {
        if (!a.mutation_intents || op == unsigned(Operation::Duplicate)) return false;
        if (a.reading) log.manifest = std::make_shared<ManifestTransfer>();
        auto &m = *log.manifest;
        for (auto root : {&m.base, &m.destination}) {
            if (!a.text(root->path) || !a.version(root->version)) return false;
            std::string checked;
            if (root->path != "/" && !decode_path(encode_path(root->path), checked)) return false;
        }
        size_t dirs = m.folders.size();
        if (!a.number(dirs) || dirs > 32768) return false;
        auto it = m.folders.begin();
        for (size_t i = 0; i < dirs; ++i) {
            std::string path;
            file_version_t version{};
            if (!a.reading) { path = it->first; version = it->second; ++it; }
            if (!a.path(path) || !below_base(path, m.destination.path) || reserved_trash_path(path) ||
                !a.version(version, true) || (parent_of(path) != m.destination.path && !m.folders.count(parent_of(path)))) return false;
            if (a.reading && !m.folders.emplace(path, version).second) return false;
        }
        if (!a.path(m.publishing, true)) return false;
        if (!m.publishing.empty() && (!m.folders.count(m.publishing) || m.folders.at(m.publishing).filesystem ||
            !a.path(m.staging.path) || !a.version(m.staging.version) || parent_of(m.staging.path) != parent_of(m.publishing) ||
            m.staging.path == m.publishing || m.staging.path.compare(m.staging.path.rfind('/') + 1, 8, ".sz-dir-"))) return false;
    }
    std::set<std::string> sources;
    for (size_t n = 0; n < count; ++n) {
        if (a.reading) log.items.emplace_back();
        auto &item = log.items[n];
        auto &p = *item.plan;
        p.subset = batch == 3 && !n;
        p.continuation = batch == 3 && n;
        p.split_origin = batch == 4 && n + 1 == log.split;
        p.split_tail = batch == 4 && n + 1 == count;
        // Bit 2: deferred before a complete snapshot. Older readers reject
        // this record rather than interpreting an empty tree as completed.
        unsigned flags = item.skipped | (item.removing << 1) | (p.tree.empty() ? 4 : 0);
        if (!a.path(item.source.path) || !a.version(item.source.version, true) ||
            !a.path(item.target) || !a.version(p.source_parent.version, true) || !a.version(p.destination_parent.version) ||
            !a.number(flags) || flags > 4 || !a.number(item.remaining)) return false;
        item.skipped = flags & 1;
        if (p.split_tail ? item.source.path != log.items[log.split - 1].source.path :
            p.continuation ? item.source.path != log.items.front().source.path : !sources.insert(item.source.path).second)
            return false;
        item.removing = flags & 2;
        p.source_parent.path = parent_of(item.source.path);
        p.destination_parent.path = parent_of(item.target);
        if (log.manifest) {
            auto &m = *log.manifest;
            if (!below_base(item.source.path, m.base.path) || !below_base(item.target, m.destination.path) ||
                reserved_trash_path(item.target) || flags == 4 || (!item.skipped &&
                p.destination_parent.path != m.destination.path && !m.folders.count(p.destination_parent.path))) return false;
            if (a.reading) {
                m.targets.emplace(item.source.path, item.target);
                if (!item.skipped) p.destination_parent = manifest_parent(m, item.target);
            }
        }
        if (flags == 4) {
            if (batch == 3 || p.split_origin || p.split_tail) return false;
            if (!log.batch || !a.mutation_intents || item.remaining || !p.steps.empty() ||
                (!item.source.version.filesystem && log.operation != Operation::Copy) ||
                !a.number(p.deferred) || (!access_failure(p.deferred) && p.deferred != EAGAIN)) return false;
            continue;
        }
        if (!item.source.version.filesystem || !p.source_parent.version.filesystem) return false;
        Receipt snapshot;
        snapshot.published = item.source.path;
        snapshot.tree.swap(p.tree);
        bool valid = a.tree(snapshot, true);
        snapshot.tree.swap(p.tree);
        if (!valid || p.tree.empty() || !same(p.tree.front().source, item.source.version) ||
            item.remaining > p.tree.size()) return false;
        size_t steps = p.steps.size(), next = 0;
        if (!a.number(steps) || steps > p.tree.size()) return false;
        std::vector<size_t> ends(p.tree.size());
        for (size_t i = p.tree.size(); i-- > 0;) {
            ends[i] = std::max(ends[i], i + 1);
            auto parent = p.tree[i].parent;
            ends[parent] = std::max(ends[parent], ends[i]);
        }
        std::set<std::string> names;
        std::vector<size_t> ancestors{0};
        for (size_t i = 1; i < p.tree.size(); ++i) {
            const auto &e = p.tree[i];
            while (!ancestors.empty() && ancestors.back() != e.parent) ancestors.pop_back();
            if (ancestors.empty() || !names.insert(e.suffix).second ||
                e.source.filesystem != item.source.version.filesystem) return false;
            if (S_ISDIR(e.st.st_mode)) ancestors.push_back(i);
        }
        for (size_t i = 0; i < steps; ++i) {
            if (a.reading) p.steps.emplace_back();
            auto &s = p.steps[i];
            unsigned naming = static_cast<unsigned>(s.naming);
            auto state = publication_state(s);
            if (!a.number(s.index) || s.index != next || next >= p.tree.size() || !a.number(s.end) ||
                s.end != ends[next] || !a.version(s.folder, true) || !a.version(s.replace, true) ||
                !a.number(naming) || naming > static_cast<unsigned>(Naming::Alternate) || !a.number(state) ||
                state > PublicationState::Skipped ||
                !a.number(s.reclaim_sectors) || !a.number(s.target_links) || !a.text(s.published_name, component_limit) ||
                s.published_name.find('/') != std::string::npos || !a.path(s.temporary, true) || !a.number(s.ready) ||
                s.ready > s.end - s.index || (s.ready && s.temporary.empty()) ||
                !a.number(s.finalized) || s.finalized > s.ready || (s.finalized && s.ready != s.end - s.index) ||
                !a.path(s.scratch, true)) return false;
            s.naming = static_cast<Naming>(naming);
            s.skipped = state == PublicationState::Skipped;
            s.done = state == PublicationState::Confirmed;
            s.sync_failed = state == PublicationState::NeedsSync;
            // High bits distinguish local merge intents from legacy review
            // flags. Older readers reject them rather than replaying a move.
            unsigned review = s.review_target | (!s.backup.empty() << 1) | (s.protected_target << 2) |
                              (static_cast<unsigned>(s.cleanup) << 3);
            if (a.mutation_intents && (!a.number(s.mutation) || !a.number(s.alias_owner) ||
                !a.number(s.initial_mode) || !a.number(review) || review > 31)) return false;
            s.review_target = review & 1;
            s.protected_target = review & 4;
            s.cleanup = static_cast<Cleanup>(review >> 3);
            const bool local = p.local_merge(log.operation == Operation::Move);
            if ((!local && review > 1) || (s.protected_target && !(review & 2)) ||
                (s.cleanup != Cleanup::Pending && !s.folder.filesystem)) return false;
            if (local && (p.source_parent.version.filesystem != item.source.version.filesystem ||
                !s.temporary.empty() || (s.folder.filesystem && s.folder.filesystem != item.source.version.filesystem) ||
                (s.replace.filesystem && (!next || s.replace.filesystem != item.source.version.filesystem ||
                 !S_ISREG(p.tree[next].st.st_mode) || (!s.published_name.empty() && !s.protected_target))))) return false;
            if (review & 2) {
                if (!s.replace.filesystem || s.skipped || !a.path(s.backup) ||
                    parent_of(s.backup) != parent_of(branch_path(item, s)) ||
                    s.backup.find(parent_of(branch_path(item, s)) + "/.szponter-undo-") != 0 ||
                    s.backup == branch_path(item, s)) return false;
            }
            if (s.mutation) {
                if (s.mutation <= next || s.mutation > s.end || s.temporary.empty() || !s.scratch.empty() ||
                    state != PublicationState::Before) return false;
                const auto &entry = p.tree[s.mutation - 1];
                if (s.alias_owner) {
                    // A self-owner denotes a link from an earlier confirmed
                    // branch. Its pre-link version is stored in the entry.
                    if (s.alias_owner == s.mutation && ((log.operation == Operation::Move && batch != 3) || !entry.staged.filesystem ||
                        same_object(entry.staged, entry.source) || entry.st.st_nlink < 2)) return false;
                    if (s.mutation != next + s.ready + 1 || s.alias_owner <= next || s.alias_owner > s.mutation ||
                        !S_ISREG(entry.st.st_mode) || !same(entry.source, p.tree[s.alias_owner - 1].source)) return false;
                } else if (s.ready != s.end - next || !S_ISDIR(entry.st.st_mode) || !S_ISDIR(s.initial_mode) ||
                           s.mutation > s.end - s.finalized) return false;
            } else if (s.alias_owner || s.initial_mode) return false;
            if (!s.scratch.empty() && (!s.ready || s.ready == s.end - s.index ||
                parent_of(s.scratch) != parent_of(s.temporary) || !p.tree[next + s.ready].staged.filesystem)) return false;
            if (publication_state(s) != state || s.published_name == "." || s.published_name == ".." ||
                ((s.done || s.sync_failed) && s.published_name.empty()) || (s.folder.filesystem && !S_ISDIR(p.tree[next].st.st_mode)) ||
                (!s.temporary.empty() && parent_of(s.temporary) != parent_of(branch_path(item, s))) ||
                (!s.published_name.empty() && (!fits(branch_path(item, s)) || !p.tree[next].staged.filesystem))) return false;
            for (size_t j = 0; j < s.ready; ++j) {
                const auto &e = p.tree[next + j];
                if (e.staged_owner < next || !e.staged.filesystem ||
                    !same(e.staged, p.tree[e.staged_owner].staged) || !same(e.source, p.tree[e.staged_owner].source)) return false;
            }
            if (!s.published_name.empty()) {
                if (s.folder.filesystem || (s.temporary.empty() ? log.operation != Operation::Move ||
                    (!local && (next || s.replace.filesystem)) : s.ready != s.end - next)) return false;
                const auto path = branch_path(item, s);
                for (size_t j = next; j < s.end; ++j) {
                    const auto &e = p.tree[j];
                    if (local && !same(renamed_version(e, j == next), e.staged)) return false;
                    if (path + e.suffix.substr(p.tree[next].suffix.size()) !=
                        (next ? item.target : path) + e.destination_suffix()) return false;
                }
            }
            next = s.folder.filesystem ? next + 1 : s.end;
        }
        if (steps && next != p.tree.size()) return false;
        if (log.project && (log.operation != Operation::Copy || steps != 1 || flags ||
            p.steps.front().naming != Naming::Fixed || p.steps.front().replace.filesystem ||
            p.steps.front().folder.filesystem || p.steps.front().skipped || branch_path(item, p.steps.front()) != item.target ||
            !S_ISDIR(p.tree.front().st.st_mode) || inside(item.target, item.source.path) ||
            item.source.version.filesystem != p.source_parent.version.filesystem ||
            std::any_of(p.tree.begin(), p.tree.end(), [](const Entry &e) {
                return S_ISLNK(e.st.st_mode) || (S_ISREG(e.st.st_mode) && e.st.st_nlink != 1) || (e.st.st_mode & 0022);
            }))) return false;
        if (item.removing && (log.operation != Operation::Move || !steps || item.skipped || p.split_tail ||
            (!p.split_origin &&
            std::any_of(p.steps.begin(), p.steps.end(), [](const auto &s) {
                return s.skipped || (!s.folder.filesystem && !s.done);
            })))) return false;
    }
    if (batch == 4) {
        auto &old = log.items[log.split - 1];
        auto &tail = log.items.back();
        if (old.skipped || old.plan->steps.empty() || !old.plan->steps.front().folder.filesystem ||
            tail.plan->steps.empty() || !same_object(old.plan->source_parent.version, tail.plan->source_parent.version) ||
            inside(old.target, tail.target) || inside(tail.target, old.target) || inside(tail.target, old.source.path) ||
            !project_remaining(*old.plan, *tail.plan, true) ||
            std::any_of(tail.plan->steps.begin(), tail.plan->steps.end(), [](const auto &s) {
                return s.replace.filesystem || (!s.published_name.empty() && s.temporary.empty());
            })) return false;
        if (old.removing && (tail.skipped || tail.plan->unfinished() ||
            std::any_of(old.plan->steps.begin(), old.plan->steps.end(), [](const auto &s) { return s.skipped; }) ||
            std::any_of(tail.plan->steps.begin(), tail.plan->steps.end(), [](const auto &s) { return s.skipped; }))) return false;
    }
    if (batch == 3) {
        auto &first = log.items.front();
        auto &second = log.items.back();
        if (first.target != second.target || !same_object(first.source.version, second.source.version) ||
            !same_object(first.plan->destination_parent.version, second.plan->destination_parent.version) ||
            first.plan->steps.empty() || first.plan->tree.size() < 2 || second.plan->tree.size() < 2) return false;
        std::map<std::string, Entry *> shared;
        for (auto &e : first.plan->tree) shared.emplace(e.suffix, &e);
        for (const auto &e : second.plan->tree) {
            auto it = shared.find(e.suffix);
            if (it == shared.end()) continue;
            if (!S_ISDIR(e.st.st_mode) || !same_object(e.source, it->second->source)) return false;
            it->second->shared_parent = true;
        }
        for (const auto &s : first.plan->steps) if (first.plan->tree[s.index].shared_parent &&
            (s.skipped || s.naming == Naming::Alternate || (!s.published_name.empty() &&
             branch_path(first, s) != first.target + first.plan->tree[s.index].suffix))) return false;
        if (second.plan->tree.front().staged.filesystem &&
            (first.plan->unfinished() || !first.plan->has_publications() ||
             (log.operation == Operation::Move && (!first.removing || first.remaining)))) return false;
    }
    return !a.mutation_intents || a.number(log.boot_cookie);
}

// Ext2 version keys incorporate the volume UUID. Ramfs/tmpfs mount numbers
// and generations can repeat after boot. Bind such plans to a private token
// on the kernel's volatile /tmp, shared by all windows of this account.
Result guard_boot(TransferLog &log, bool creating) {
    for (const auto &item : log.items) {
        if (log.operation == Operation::Move && persistent_volume(item.source.version) &&
            !persistent_volume(item.plan->destination_parent.version))
            return fail(EXDEV, tr("volatile destination; use Copy to retain the original", "cel nietrwały; użyj Kopiuj, aby zachować oryginał"));
    }
    if ((!log.manifest || (persistent_volume(log.manifest->base.version) &&
         persistent_volume(log.manifest->destination.version))) &&
        std::all_of(log.items.begin(), log.items.end(), [](const auto &item) {
        return (!item.source.version.filesystem || persistent_volume(item.source.version)) &&
               (!item.plan->source_parent.version.filesystem || persistent_volume(item.plan->source_parent.version)) &&
               persistent_volume(item.plan->destination_parent.version);
    })) return ok();
    if (!creating && !log.boot_cookie) return fail(EAGAIN, tr("unconfirmed volatile volume", "niepotwierdzony wolumin nietrwały"));
    const auto path = "/tmp/.szponter-boot-" + std::to_string(geteuid());
    const int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    int fd = open(path.c_str(), flags | O_RDONLY);
    bool fresh = false;
    if (fd < 0 && errno == ENOENT && creating) {
        fd = open(path.c_str(), flags | O_WRONLY | O_CREAT | O_EXCL, 0600);
        fresh = fd >= 0;
    }
    if (fd < 0) return fail(errno, tr("volatile volume session unavailable", "sesja woluminu nietrwałego niedostępna"));
    auto r = ok();
    struct stat st{};
    struct statfs fs{};
    unsigned long cookie{};
    if (fstat(fd, &st) || fstatfs(fd, &fs)) r = fail(errno, tr("inspect volatile session", "kontrola sesji nietrwałej"));
    else if (fs.f_type != 0x01021994 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
             st.st_nlink != 1 || (st.st_mode & 0077)) r = fail(EACCES, tr("unsafe volatile session", "niebezpieczna sesja nietrwała"));
    else if (fresh) {
        if (getentropy(&cookie, sizeof(cookie)) || !cookie ||
            retry([&] { return write(fd, &cookie, sizeof(cookie)); }) != sizeof(cookie))
            r = fail(EIO, tr("create volatile session", "tworzenie sesji nietrwałej"));
    } else if (st.st_size != sizeof(cookie) || retry([&] { return read(fd, &cookie, sizeof(cookie)); }) != sizeof(cookie) || !cookie)
        r = fail(EIO, tr("read volatile session", "odczyt sesji nietrwałej"));
    finish(fd, r);
    if (r.ok && !creating && cookie != log.boot_cookie) return fail(EAGAIN, tr("volatile volume restarted", "wolumin nietrwały uruchomiony ponownie"));
    if (r.ok) log.boot_cookie = cookie;
    return r;
}

Result checkpoint(TransferLog &log) {
    if (log.error) return fail(log.error, tr("transfer journal stopped", "dziennik transferu zatrzymany"));
    ++log.revision;
    auto r = log.owner->save();
    if (!r.ok) log.error = r.error;
    return r;
}

std::string pending_document(TransferLog &log) { return log.step->scratch; }

Result stage_mutation(TransferLog &log, size_t index, mode_t initial, size_t owner) {
    auto &s = *log.step;
    s.mutation = s.index + index + 1;
    s.initial_mode = initial;
    s.alias_owner = initial ? 0 : s.index + owner + 1;
    return checkpoint(log);
}

Result stage_intent(TransferLog &log, const std::string &scratch, const file_version_t &version) {
    auto &s = *log.step;
    const auto &plan = *log.current->plan;
    const auto &folder = s.index ? plan.tree[plan.tree[s.index].parent].staged : plan.destination_parent.version;
    auto r = sync_folder(parent_of(scratch), folder);
    if (!r.ok) return r;
    s.mutation = s.alias_owner = s.initial_mode = 0;
    s.scratch = scratch;
    log.current->plan->tree[s.index + s.ready].staged = version;
    return checkpoint(log);
}

Result staged_prefix(TransferLog &log, const Tree &tree, const std::string &tmp, size_t ready, size_t finalized) {
    auto &s = *log.step;
    // The state directory may be on a different disk. Its fsync cannot
    // establish durability of the name we just added to the staging tree.
    if (ready > s.ready) {
        const auto &plan = *log.current->plan;
        const auto &parent = ready > 1 ? tree[tree[ready - 1].parent].staged :
            s.index ? plan.tree[plan.tree[s.index].parent].staged : plan.destination_parent.version;
        auto r = sync_folder(parent_of(tmp + tree[ready - 1].suffix), parent);
        if (!r.ok) return r;
    }
    s.mutation = s.alias_owner = s.initial_mode = 0;
    s.temporary = tmp;
    s.scratch.clear();
    s.ready = ready;
    s.finalized = finalized;
    for (size_t i = 0; i < ready; ++i) {
        auto &e = log.current->plan->tree[s.index + i];
        e.staged = tree[tree[i].staged_owner].staged;
        e.staged_owner = s.index + tree[i].staged_owner;
    }
    return checkpoint(log);
}

Result before_publish(TransferLog &log, const Tree &tree, const std::string &dst,
                      const std::string &temporary, Naming naming) {
    auto &item = *log.current;
    auto &step = *log.step;
    step.temporary = temporary;
    step.ready = temporary.empty() ? 0 : tree.size();
    if (!step.index || !temporary.empty()) step.naming = naming;
    step.published_name = dst.substr(dst.find_last_of('/') + 1);
    for (size_t i = 0; i < tree.size(); ++i) {
        auto &e = item.plan->tree[step.index + i];
        e.staged = temporary.empty() ? tree[i].source : tree[tree[i].staged_owner].staged;
        if (temporary.empty() && !i) e.staged = renamed_version(tree[i], step.index ||
            !same_object(item.plan->source_parent.version, item.plan->destination_parent.version));
        e.staged_owner = step.index + (temporary.empty() ? i : tree[i].staged_owner);
        if (step.index) e.merged_suffix = dst.substr(item.target.size()) + tree[i].suffix;
    }
    // This write changes the global tree epoch. Take the publication fence
    // only after the intent and exact staged versions are durable.
    return checkpoint(log);
}

Result awaiting_sync(TransferLog &log) {
    log.step->sync_failed = true;
    return checkpoint(log);
}

void account_rename(LogItem &item, const LogStep &step) {
    if (!step.index) { item.removing = true; return; }
    auto &tree = item.plan->tree;
    ++tree[tree[step.index].parent].source.changes;
    item.source.version = tree.front().source;
}

Result published_step(TransferLog &log, bool renamed) {
    log.step->sync_failed = false;
    log.step->done = true;
    if (renamed) account_rename(*log.current, *log.step);
    auto r = checkpoint(log);
    if (r.ok) index_copies(log, *log.current, *log.step);
    return r;
}

Result removal_checkpoint(TransferLog &log, size_t remaining) {
    auto &item = *log.current;
    item.removing = true;
    item.remaining = remaining;
    if (!remaining) {
        auto r = sync_folder(item.plan->source_parent.path, item.plan->source_parent.version);
        if (!r.ok) { log.error = r.error; return r; }
    }
    return checkpoint(log);
}

#include "TransferPreflight.inc"

Result begin_transfer(Progress &p, Request &request, TransferLog &log) {
    if (getentropy(&log.id, sizeof(log.id)) || !log.id ||
        std::any_of(log.owner->groups.begin(), log.owner->groups.end(), [&](auto &g) { return g.id == log.id; }))
        return fail(EIO, tr("transfer identifier", "identyfikator transferu"));
    log.operation = request.operation;
    log.batch = !request.sources.empty();
    log.project = bool(request.document_template.project);
    if (log.project && (log.operation != Operation::Copy || log.batch)) return fail(EINVAL, tr("invalid project transfer", "błędny transfer projektu"));
    if (!request.source_parents.empty() && ((!request.manifest && log.operation != Operation::Move) ||
        request.source_parents.size() != request.sources.size())) return fail(EINVAL, tr("invalid move selection", "błędny wybór do przeniesienia"));
    if (log.batch) {
        auto r = plan_collection(p, request, log, false);
        if (!r.ok) return collection_review(request, log, std::move(r));
        if (r.deferred) {
            request.sources.clear();
            for (const auto &item : log.items) {
                if (item.plan->deferred) request.protected_sources.push_back(item.source.path);
                else request.sources.push_back(item.source);
            }
            request.source_parents.clear();
            request.planned.clear();
            p.count = request.sources.size();
        }
        if (log.items.front().plan->subset) {
            auto &next = log.items.emplace_back();
            auto &first = log.items.front();
            next.source = first.source;
            next.target = first.target;
            next.plan->continuation = true;
            next.plan->source_parent = first.plan->source_parent;
            next.plan->destination_parent = first.plan->destination_parent;
            next.plan->tree.swap(first.plan->later);
        }
        request.snapshot_sources = false;
    } else {
        auto &item = log.items.emplace_back();
        item.source = {request.source, request.version};
        item.target = request.destination;
        auto &plan = *item.plan;
        if (log.project) {
            auto r = plan_project(p, request, plan);
            if (!r.ok) { r.capacity = p.capacity; return r; }
        } else {
            auto r = pin_parent(item.target, plan.destination_parent, request.directory);
            if (r.ok) r = pin_parent(item.source.path, plan.source_parent);
            if (r.ok) r = check(item.source.path, item.source.version);
            if (r.ok) r = snapshot(p, plan.tree, item.source.path);
            if (!r.ok) return r;
            if (!same(item.source.version, plan.tree.front().source)) return fail(EAGAIN, tr("source changed", "źródło zmienione"));
        }
    }
    if (p.stop) return cancelled();
    auto boot = guard_boot(log, true);
    if (!boot.ok) return boot;
    auto saved = checkpoint(log);
    if (!saved.ok || !log.manifest) return saved;
    saved = manifest_folders(p, log, true);
    if (saved.ok) saved = checkpoint(log);
    return saved;
}

bool needs_removal(const TransferLog &log, const LogItem &item) {
    const auto &plan = *item.plan;
    if (plan.split_origin) return false;
    if (plan.split_tail) {
        const auto &old = log.items[log.split - 1];
        auto skipped = [](const auto &s) { return s.skipped; };
        return log.operation == Operation::Move && !item.skipped && !plan.unfinished() &&
            (!old.removing || old.remaining) && std::none_of(plan.steps.begin(), plan.steps.end(), skipped) &&
            std::none_of(old.plan->steps.begin(), old.plan->steps.end(), skipped);
    }
    if (plan.local_merge(log.operation == Operation::Move))
        return !item.skipped && !plan.unfinished() && (plan.steps.front().cleanup == Cleanup::Pending ||
                                                     plan.steps.front().cleanup == Cleanup::Removing);
    return log.operation == Operation::Move && !item.skipped && !plan.steps.empty() && !plan.unfinished() &&
        (!item.removing || item.remaining) &&
        std::none_of(plan.steps.begin(), plan.steps.end(), [](auto &s) { return s.skipped; });
}

bool pending_item(const TransferLog &log, const LogItem &item) {
    if (item.plan->split_origin) return false;
    if (item.plan->continuation && !item.plan->tree.front().staged.filesystem) return false;
    return !item.skipped && (item.plan->steps.empty() || item.plan->unfinished() || needs_removal(log, item));
}

// Bind the second projection only after the first has finished. Predict the
// effects of our own unlinks; never adopt a fresh source version on restart.
bool activate_branches(TransferLog &log) {
    auto &first = log.items.front();
    if (!first.plan->subset || pending_item(log, first) || first.skipped) return false;
    auto &next = log.items.back();
    if (next.plan->tree.front().staged.filesystem) return false;
    std::map<std::string, Entry *> parents;
    for (auto &e : next.plan->tree) parents.emplace(e.suffix, &e);
    const auto &tree = first.plan->tree;
    for (const auto &e : tree) {
        if (e.shared_parent) parents.at(e.suffix)->staged = e.staged;
        else if (first.removing && tree[e.parent].shared_parent) ++parents.at(tree[e.parent].suffix)->source.changes;
    }
    next.source.version = next.plan->tree.front().source;
    return true;
}

// erase consumes a preorder tree backwards. Only a missing suffix, with
// exactly the predicted parent/link counters, can extend a saved checkpoint.
Result remaining_source(Progress &p, LogItem &item, Tree &tree) {
    if (tree.empty()) tree = item.plan->tree;
    if (item.removing) {
        while (!tree.empty()) {
            const auto &e = tree.back();
            if (e.shared_parent) {
                auto checked = check(item.source.path + e.suffix, e.source);
                if (!checked.ok) return checked;
                tree.pop_back();
                continue;
            }
            file_version_t actual{};
            if (!szpont_lversion((item.source.path + e.suffix).c_str(), &actual)) break;
            if (errno != ENOENT) return fail(errno, tr("inspect remaining source", "kontrola pozostałego źródła"));
            if (tree.size() > 1) {
                ++tree[e.parent].source.changes;
                if (S_ISREG(e.st.st_mode) && e.st.st_nlink > 1)
                    for (size_t j = 0; j + 1 < tree.size(); ++j)
                        if (same(tree[j].source, e.source)) ++tree[j].source.changes;
            }
            tree.pop_back();
        }
        if (tree.size() > item.remaining) return fail(EAGAIN, tr("removed source reappeared", "usunięte źródło pojawiło się ponownie"));
    }
    auto r = validate(p, tree, item.source.path, false);
    if (r.ok && item.removing) item.remaining = tree.size();
    return r;
}

// link() advances the versions of already published names too. Resolve the
// one outstanding intent before checking any of those older snapshots.
Result reconcile_links(TransferLog &log) {
    log.copies.clear();
    for (auto &item : log.items)
        for (auto &s : item.plan->steps) index_copies(log, item, s);
    for (auto &item : log.items) for (auto &s : item.plan->steps) {
        if (!s.alias_owner) continue;
        auto &tree = item.plan->tree;
        auto &entry = tree[s.mutation - 1];
        const auto owner = s.alias_owner - 1;
        const auto before = tree[owner].staged;
        if (s.alias_owner == s.mutation) {
            auto it = log.copies.find({item.plan->destination_parent.version.filesystem, version_key(entry.source)});
            if (it == log.copies.end() || !same(it->second.front().entry->staged, before))
                return fail(EAGAIN, tr("missing confirmed hard link owner", "brak potwierdzonego właściciela dowiązania twardego"));
        }
        auto path = s.temporary + entry.suffix.substr(tree[s.index].suffix.size());
        file_version_t actual{};
        if (!retry([&] { return szpont_lversion(path.c_str(), &actual); })) {
            auto expected = before;
            ++expected.changes;
            if (!same(actual, expected)) return fail(EAGAIN, tr("staged hard link changed", "tymczasowe dowiązanie twarde zmienione"));
            advance_copies(log, entry, before);
            for (size_t i = s.index; i < s.index + s.ready; ++i)
                if (tree[i].staged_owner == owner) tree[i].staged = expected;
            entry.staged = expected;
            entry.staged_owner = owner;
            if (s.ready) ++tree[entry.parent].staged.changes;
            const auto &folder = s.ready || s.index ? tree[entry.parent].staged : item.plan->destination_parent.version;
            auto r = sync_folder(parent_of(path), folder);
            if (!r.ok) return r;
            ++s.ready;
        } else if (errno != ENOENT) return fail(errno, tr("inspect staged hard link", "kontrola tymczasowego dowiązania twardego"));
        s.mutation = s.alias_owner = 0;
    }
    return ok();
}

Result reconcile_staging(Progress &p, TransferPlan &plan, LogStep &s) {
    const auto &root = plan.tree[s.index];
    auto path_of = [&](const Entry &e) { return s.temporary + e.suffix.substr(root.suffix.size()); };
    if (s.mutation) {
        auto &entry = plan.tree[s.mutation - 1];
        auto path = path_of(entry);
        file_version_t actual{};
        {
            struct stat st{};
            const auto epoch = szpont_tree_epoch();
            if (retry([&] { return szpont_lversion(path.c_str(), &actual); }) ||
                retry([&] { return lstat(path.c_str(), &st); })) return fail(errno, tr("inspect staged metadata", "kontrola tymczasowych metadanych"));
            const auto mode = entry.st.st_mode & 0777;
            const auto initial = s.initial_mode & 0777;
            auto expected = entry.staged;
            bool permitted = same(actual, expected) && (st.st_mode & 0777) == initial;
            if (mode != initial) {
                ++expected.changes;
                permitted |= same(actual, expected) && (st.st_mode & 0777) == mode;
            }
            ++expected.changes;
            permitted |= same(actual, expected) && (st.st_mode & 0777) == mode &&
                st.st_mtim.tv_sec == entry.st.st_mtim.tv_sec &&
                st.st_mtim.tv_nsec == (persistent_volume(actual) ? 0 : entry.st.st_mtim.tv_nsec);
            if (!permitted || !S_ISDIR(st.st_mode) || epoch != szpont_tree_epoch())
                return fail(EAGAIN, tr("staged directory metadata changed", "metadane tymczasowego katalogu zmienione"));
            // A matching counter alone could also mean a new child. Check
            // the direct names before accepting any metadata-only delta.
            if (!same(entry.staged, actual)) {
                Tree observed;
                std::vector<PendingEntry> children;
                auto r = inspect_entry(p, observed, path, {{}, 0}, children);
                if (!r.ok) return r;
                --p.total_entries;
                std::set<std::string> expected_names;
                for (size_t j = s.mutation; j < s.end; ++j) {
                    const auto &child = plan.tree[j];
                    if (child.parent == s.mutation - 1)
                        expected_names.insert(child.suffix.substr(entry.suffix.size()));
                }
                if (!same(observed.front().source, actual) || children.size() != expected_names.size())
                    return fail(EAGAIN, tr("staged directory contents changed", "zawartość tymczasowego katalogu zmieniona"));
                for (const auto &child : children)
                    if (!expected_names.erase(child.suffix)) return fail(EAGAIN, tr("unexpected staged child", "nieoczekiwany wpis tymczasowy"));
            }
            // Finalization is idempotent; retry the guarded metadata and sync.
            entry.staged = actual;
        }
        s.mutation = s.alias_owner = s.initial_mode = 0;
    }
    if (!s.scratch.empty()) {
        auto &entry = plan.tree[s.index + s.ready];
        const auto dst = path_of(entry);
        file_version_t v{};
        if (retry([&] { return szpont_lversion(s.scratch.c_str(), &v); })) {
            if (errno != ENOENT) return fail(errno, tr("inspect staged document", "kontrola tymczasowego dokumentu"));
            auto r = check(dst, entry.staged);
            if (!r.ok) return r;
            ++plan.tree[entry.parent].staged.changes;
            ++s.ready;
            s.scratch.clear();
        } else if (!same(v, entry.staged) || !retry([&] { return szpont_lversion(dst.c_str(), &v); }) || errno != ENOENT)
            return fail(EAGAIN, tr("ambiguous staged document", "niejednoznaczny dokument tymczasowy"));
    }
    for (size_t i = s.index; i < s.end; ++i) {
        if (p.stop) return cancelled();
        auto &e = plan.tree[i];
        if (i - s.index < s.ready) {
            auto r = check(path_of(e), e.staged);
            if (!r.ok) return fail(r.error, tr("temporary tree changed", "drzewo tymczasowe zmienione"));
        } else if (s.scratch.empty() || i != s.index + s.ready) {
            e.staged = {};
            e.staged_owner = i;
        }
        e.merged_suffix.clear();
    }
    return ok();
}

void account_folder(LogItem &item, LogStep &step) {
    step.cleanup = Cleanup::Removed;
    account_rename(item, step);
}

// A reverse pass touches containers only. No recursive deletion, even if
// an unexpected child was inserted between validation and the syscall.
Result cleanup_local_merge(Progress &p, TransferLog &log, LogItem &item) {
    auto &plan = *item.plan;
    std::set<size_t> kept;
    auto result = ok();
    for (auto it = plan.steps.rbegin(); it != plan.steps.rend(); ++it) {
        auto &s = *it;
        const auto &e = plan.tree[s.index];
        if (s.skipped || kept.count(s.index) || s.cleanup == Cleanup::Retained) {
            if (s.index) kept.insert(e.parent);
            if (s.folder.filesystem) s.cleanup = Cleanup::Retained;
            continue;
        }
        if (!s.folder.filesystem || s.cleanup == Cleanup::Removed) continue;
        p.gate = Gate::Open;
        if (p.stop) return cancelled();
        s.cleanup = Cleanup::Removing;
        auto r = checkpoint(log);
        if (!r.ok) return r;
        auto path = item.source.path + e.suffix;
        auto epoch = szpont_tree_epoch();
        Source parent, destination;
        const auto &expected = s.index ? plan.tree[e.parent].source : plan.source_parent.version;
        r = pin_parent(path, parent, expected);
        if (r.ok && s.index && !same(parent.version, expected)) return fail(EAGAIN, tr("merge parent changed", "katalog nadrzędny scalania zmieniony"));
        if (r.ok) r = check(path, e.source);
        if (r.ok) r = directories(branch_path(item, s), destination);
        if (!r.ok) return r;
        if (!same_object(destination.version, s.folder)) return fail(EAGAIN, tr("merge destination replaced", "cel scalania podmieniony"));
        if (!p.commit()) return cancelled();
        p.phase = Phase::Removing;
        if (szpont_publish_tree(path.c_str(), nullptr, &e.source, &parent.version, epoch))
            return fail(errno, tr("remove empty merge folder", "usuwanie pustego katalogu scalania"));
        account_folder(item, s);
        result.published = true;
        r = sync_folder(parent.path, parent.version);
        if (!r.ok) { r.sync_failed = true; return r; }
        r = checkpoint(log);
        if (!r.ok) return r;
    }
    if (plan.steps.front().cleanup == Cleanup::Retained) {
        auto saved = checkpoint(log);
        if (!saved.ok) return saved;
    }
    return result;
}

Result reconcile(Progress &p, TransferLog &log, LogItem &item, bool rollback = false) {
    auto &plan = *item.plan;
    const bool local = plan.local_merge(log.operation == Operation::Move);
    Source parent;
    auto r = pin_parent(item.target, parent, plan.destination_parent.version);
    // A project never mutates the source. Validate it in run_transfer_item
    // on resume, so rollback can still remove verified staging without it.
    if (r.ok && !log.project) r = pin_parent(item.source.path, parent, plan.source_parent.version);
    if (!r.ok) return r;
    for (auto &step : plan.steps) {
        if (p.stop) return cancelled();
        if (step.skipped) continue;
        if (plan.split_origin && !step.folder.filesystem && !step.done) continue;
        auto &root = plan.tree[step.index];
        auto path = branch_path(item, step);
        file_version_t v{};
        bool exists = !retry([&] { return szpont_lversion(path.c_str(), &v); });
        if (!exists && errno != ENOENT) return fail(errno, tr("inspect transfer destination", "kontrola celu transferu"));
        if (step.folder.filesystem) {
            if (!same_object(v, step.folder)) return fail(EAGAIN, tr("merge folder replaced", "katalog scalania podmieniony"));
            root.staged = v;
            if (step.cleanup == Cleanup::Removing) {
                auto src = item.source.path + root.suffix;
                if (szpont_lversion(src.c_str(), &v)) {
                    if (errno != ENOENT) return fail(errno, tr("inspect merge removal", "kontrola usuwania przy scalaniu"));
                    r = sync_folder(parent_of(src), step.index ? plan.tree[root.parent].source : plan.source_parent.version);
                    if (!r.ok) return r;
                    account_folder(item, step);
                } else if (!same(v, root.source)) return fail(EAGAIN, tr("merge source changed", "źródło scalania zmienione"));
            }
            continue;
        }
        if (!step.backup.empty()) {
            file_version_t saved{};
            if (!szpont_lversion(step.backup.c_str(), &saved)) {
                if (!same(saved, step.replace) || (!step.protected_target && exists && same(v, saved)))
                    return fail(EAGAIN, tr("undo document changed", "dokument cofania zmieniony"));
                if (!step.protected_target) {
                    r = sync_folder(parent_of(path), plan.tree[root.parent].staged);
                    if (!r.ok) return r;
                    step.protected_target = true;
                }
            } else if (errno != ENOENT || step.protected_target) return fail(EAGAIN, tr("undo document missing", "brak dokumentu cofania"));
            else step.backup.clear();
        }
        if (!step.published_name.empty() && same(v, root.staged)) {
            // Never infer a commit from a matching name or file size.
            const bool rename = step.temporary.empty();
            auto old = rename ? item.source.path + root.suffix : step.temporary;
            if ((!step.done || rename) && (!szpont_lversion(old.c_str(), &v) || errno != ENOENT))
                return fail(EAGAIN, tr("ambiguous publication", "niejednoznaczna publikacja"));
            for (size_t i = step.index; i < step.end; ++i) {
                auto &e = plan.tree[i];
                r = check(path + e.suffix.substr(root.suffix.size()), e.staged);
                if (!r.ok) return r;
            }
            if (!step.done) {
                step.sync_failed = true;
                const auto &folder = step.index ? plan.tree[root.parent].staged : plan.destination_parent.version;
                r = sync_folder(parent_of(path), folder);
                if (r.ok && rename) r = sync_folder(parent_of(old), step.index ? plan.tree[root.parent].source : plan.source_parent.version);
                if (!r.ok) return r;
                step.sync_failed = false;
                if (rename) account_rename(item, step);
            }
            step.done = true;
        } else {
            if (step.done || step.sync_failed) return fail(EAGAIN, tr("published destination changed", "opublikowany cel zmieniony"));
            if (step.protected_target) {
                if (exists && !rollback) return fail(EAGAIN, tr("protected destination occupied", "chroniony cel zajęty"));
                step.published_name.clear();
                continue;
            }
            if (log.project) step.review_target = exists;
            else step.review_target |= step.replace.filesystem ? !same(v, step.replace) :
                exists && (step.naming != Naming::Alternate || !step.published_name.empty());
            step.published_name.clear();
            if (!step.ready) step.temporary.clear();
            r = reconcile_staging(p, plan, step);
            if (!r.ok) return r;
        }
    }
    if (plan.split_origin || (plan.split_tail && log.items[log.split - 1].removing)) return ok();
    if (local) return rollback ? ok() : validate_source(p, plan, item.source.path, true);
    if (!log.project && (pending_item(log, item) || item.removing)) {
        Tree rest;
        r = remaining_source(p, item, rest);
        if (r.ok && item.removing) r = sync_folder(plan.source_parent.path, plan.source_parent.version);
    }
    return r;
}

// Called inside erase's epoch fence, including after a checkpoint retry.
Result check_split_parents(const TransferLog &log) {
    if (!log.split || log.current != &log.items[log.split - 1]) return ok();
    Source pinned;
    for (const auto *part : {&log.items[log.split - 1], &log.items.back()}) {
        auto r = pin_parent(part->target, pinned, part->plan->destination_parent.version);
        if (!r.ok) return r;
    }
    return ok();
}

// Reconstruct a single reverse-unlink order from the frozen original tree.
// Paths below '/' are transient; never store an absolute override in a receipt.
Result remove_split_source(Progress &p, TransferLog &log, LogItem &tail) {
    auto &old = log.items[log.split - 1];
    auto &plan = *old.plan;
    std::map<std::string, std::pair<std::string, file_version_t>> published;
    for (auto *part : {&old, &tail}) {
        auto &manifest = *part->plan;
        auto r = reconcile(p, log, *part);
        if (!r.ok) return r;
        for (const auto &s : manifest.steps) {
            if (!s.done && !s.folder.filesystem) continue;
            auto path = branch_path(*part, s);
            const auto &root = manifest.tree[s.index];
            if (s.folder.filesystem) {
                r = sync_folder(path, s.folder);
                if (!r.ok) return r;
            }
            for (size_t i = s.index; i < (s.folder.filesystem ? s.index + 1 : s.end); ++i) {
                const auto &e = manifest.tree[i];
                published.emplace(e.suffix, std::make_pair(path + e.suffix.substr(root.suffix.size()), e.staged));
            }
        }
        r = sync_folder(manifest.destination_parent.path, manifest.destination_parent.version);
        if (!r.ok) return r;
    }
    Tree tree;
    std::vector<size_t> indices(plan.tree.size());
    for (const auto &s : plan.steps) {
        if (s.done && plan.local_merge(true)) continue; // Already renamed atomically.
        for (size_t i = s.index; i < (s.folder.filesystem ? s.index + 1 : s.end); ++i) {
            indices[i] = tree.size();
            auto &e = tree.emplace_back(plan.tree[i]);
            auto it = published.find(e.suffix);
            if (it == published.end()) return fail(EAGAIN, tr("Missing branch publication", "Brak publikacji gałęzi"));
            e.parent = indices[e.parent];
            e.first = e.staged_owner = indices[i];
            e.staged = it->second.second;
            e.merged_suffix = it->second.first.substr(1);
        }
    }
    auto r = remaining_source(p, old, tree);
    if (!r.ok) return r;
    log.current = &old;
    if (tree.empty()) return removal_checkpoint(log, 0);
    p.gate = Gate::Open;
    if (p.stop) return cancelled();
    r = compare_tree(p, tree, old.source.path, "/", Phase::ComparingPublished);
    Source parent;
    if (r.ok) r = pin_parent(old.source.path, parent, plan.source_parent.version);
    if (!r.ok) return r;
    return erase(p, tree, old.source.path, false, "/", &parent.version);
}

Result resume_removal(Progress &p, TransferLog &log, LogItem &item) {
    if (item.plan->split_tail) return remove_split_source(p, log, item);
    if (item.plan->local_merge(log.operation == Operation::Move)) return cleanup_local_merge(p, log, item);
    Tree tree;
    auto r = remaining_source(p, item, tree);
    if (!r.ok || tree.empty()) return r;
    auto &plan = *item.plan;
    auto dst = branch_path(item, plan.steps.front());
    p.gate = Gate::Open;
    if (p.stop) return cancelled();
    // A crash can precede the final merge directory flush even when all
    // individual branches are acknowledged. Sync the pinned containers too.
    p.phase = Phase::Syncing;
    for (auto it = plan.steps.rbegin(); it != plan.steps.rend(); ++it) {
        if (!it->folder.filesystem) continue;
        if (p.stop) return cancelled();
        r = sync_folder(branch_path(item, *it), it->folder);
        if (!r.ok) return r;
    }
    r = sync_folder(plan.destination_parent.path, plan.destination_parent.version);
    if (!r.ok) return r;
    r = compare_tree(p, tree, item.source.path, dst, Phase::ComparingPublished);
    Source parent;
    if (r.ok) r = pin_parent(item.source.path, parent, plan.source_parent.version);
    if (!r.ok) return r;
    log.current = &item;
    return erase(p, tree, item.source.path, false, dst, &parent.version, false, nullptr, &plan.destination_parent.version);
}

// Derive receipts only from pre-publication versions, never from a fresh
// snapshot. A retained move must guard both copies when undone.
Receipts confirmed(const TransferLog &log, bool &irreversible) {
    Receipts receipts;
    std::map<std::string, std::shared_ptr<Receipt>> split_folders;
    for (const auto &item : log.items) {
        auto &plan = *item.plan;
        const bool moving = log.operation == Operation::Move;
        const bool local = plan.local_merge(moving);
        const auto &removal = plan.split_tail ? log.items[log.split - 1] : item;
        const bool removed = removal.removing && !removal.remaining;
        std::map<size_t, std::shared_ptr<Receipt>> folders;
        for (const auto &s : plan.steps) {
            const auto &root = plan.tree[s.index];
            if (s.folder.filesystem && !(plan.split_tail && root.shared_parent) &&
                (local && !plan.split_origin ? s.cleanup == Cleanup::Removed : removed)) {
                auto folder = std::make_shared<Receipt>();
                folder->original = item.source.path + root.suffix;
                folder->original_parent = plan.source_parent.version;
                folder->folder_mode = root.st.st_mode & 0777;
                if (s.index) {
                    if (folders.count(root.parent)) folder->container = folders.at(root.parent);
                    else folder->original_parent = plan.tree[root.parent].source;
                }
                folders.emplace(s.index, folder);
            }
            if (s.protected_target) {
                // Receipts run backwards: vacate the publication before
                // restoring its predecessor. Both moves are no-clobber.
                auto backup = std::make_shared<Receipt>();
                backup->published = s.backup;
                backup->original = item.target + root.suffix;
                backup->parent = backup->original_parent = plan.tree[root.parent].staged;
                Entry entry{};
                entry.source = s.replace;
                entry.st.st_mode = S_IFREG;
                entry.st.st_nlink = s.target_links;
                backup->tree.push_back(entry);
                receipts.push_back(std::move(backup));
            }
            if (!s.done) continue;
            auto path = branch_path(item, s);
            if (root.shared_parent) {
                // A staged publication may contain both new containers and
                // complete branches. Undo branches first, then remove only
                // empty containers that this publication actually created.
                for (size_t i = s.index; i < s.end;) {
                    const auto &e = plan.tree[i];
                    auto part = std::make_shared<Receipt>();
                    part->published = path + e.suffix.substr(root.suffix.size());
                    part->parent = i ? plan.tree[e.parent].staged : plan.destination_parent.version;
                    part->empty_container = e.shared_parent;
                    if (!e.shared_parent && moving) {
                        part->original = item.source.path + e.suffix;
                        part->original_parent = plan.tree[e.parent].source;
                        part->retained = !removed;
                    }
                    size_t end = i + 1;
                    if (!e.shared_parent) while (end < s.end && plan.tree[end].parent >= i) ++end;
                    for (size_t j = i; j < end; ++j) {
                        auto &child = part->tree.emplace_back(plan.tree[j]);
                        child.suffix.erase(0, e.suffix.size());
                        child.merged_suffix.clear();
                        child.parent = j == i ? 0 : child.parent - i;
                        child.first = child.staged_owner = j - i;
                        std::swap(child.source, child.staged);
                    }
                    receipts.push_back(std::move(part));
                    i = end;
                }
                continue;
            }
            if (s.replace.filesystem && !s.protected_target) {
                irreversible = true;
                receipts.erase(std::remove_if(receipts.begin(), receipts.end(), [&](auto &r) {
                    return r->published == path;
                }), receipts.end());
                continue;
            }
            auto r = std::make_shared<Receipt>();
            r->published = path;
            r->parent = s.index ? plan.tree[root.parent].staged : plan.destination_parent.version;
            if (moving) {
                r->original = item.source.path + root.suffix;
                r->original_parent = s.index ? plan.tree[root.parent].source : plan.source_parent.version;
                r->retained = !local && !removed;
                if (s.index && folders.count(root.parent)) r->container = folders.at(root.parent);
            }
            for (size_t i = s.index; i < s.end; ++i) {
                auto &e = r->tree.emplace_back(plan.tree[i]);
                e.suffix.erase(0, root.suffix.size());
                e.merged_suffix.clear();
                e.parent = i == s.index ? 0 : e.parent - s.index;
                e.first = e.staged_owner = i - s.index;
                std::swap(e.source, e.staged);
            }
            receipts.push_back(std::move(r));
        }
        if (plan.continuation && moving) {
            std::map<std::string, std::shared_ptr<Receipt>> restored;
            for (auto &[index, folder] : folders) restored.emplace(folder->original, folder);
            for (auto &receipt : receipts) if (!receipt->original.empty() && !receipt->container) {
                auto it = restored.find(parent_of(receipt->original));
                if (it != restored.end()) receipt->container = it->second;
            }
        }
        if (plan.split_origin || plan.split_tail) {
            for (auto &[index, folder] : folders) split_folders.emplace(folder->original, folder);
        } else for (auto it = folders.rbegin(); it != folders.rend(); ++it) receipts.push_back(it->second);
    }
    // A newly staged continuation can contain shared ancestors. Restore
    // those once, before either volume's children, in reverse receipt order.
    for (auto it = split_folders.rbegin(); it != split_folders.rend(); ++it) receipts.push_back(it->second);
    if (!split_folders.empty()) for (auto &receipt : receipts) {
        if (receipt->original.empty() || receipt->container) continue;
        auto it = split_folders.find(parent_of(receipt->original));
        if (it != split_folders.end()) receipt->container = it->second;
    }
    return receipts;
}

Result promote(TransferLog &log, bool discard) {
    auto &groups = log.owner->groups;
    if (!discard) {
        bool irreversible = false;
        auto receipts = confirmed(log, irreversible);
        if (irreversible) groups.clear();
        if (!receipts.empty()) {
            if (groups.size() == group_limit) groups.erase(groups.begin());
            groups.push_back({log.id, log.revision, {}, std::move(receipts)});
        }
    }
    log.id = 0;
    auto r = log.owner->save();
    if (!r.ok) log.error = r.error;
    return r;
}

bool unstarted(const LogItem &item) {
    return !item.plan->split_origin && !item.plan->split_tail && !item.plan->subset && !item.plan->continuation &&
        !item.removing && !item.skipped && std::none_of(item.plan->steps.begin(), item.plan->steps.end(),
        [](const auto &s) { return s.done || s.skipped || s.sync_failed || !s.published_name.empty() ||
                                  !s.backup.empty() || s.cleanup != Cleanup::Pending ||
                                  !s.temporary.empty() || s.mutation || s.ready || !s.scratch.empty(); });
}

// A permission repair can advance an individual file's change counter in
// a partially merged folder. Never rebuild the tree or its publication
// decisions. Only refresh untouched, independent regular files in place.
Result merge_changes(Progress &p, LogItem &item, const std::vector<Source> *approved = nullptr) {
    auto &plan = *item.plan;
    if (item.removing || plan.steps.empty() || (!plan.split_tail && !plan.steps.front().folder.filesystem)) return ok();
    std::vector<Source> observed;
    for (const auto &s : plan.steps) {
        if (s.folder.filesystem || s.done || s.skipped || !s.temporary.empty() || !s.published_name.empty()) continue;
        for (size_t i = s.index; i < s.end; ++i) {
            if (p.stop) return cancelled();
            auto &entry = plan.tree[i];
            if (!S_ISREG(entry.st.st_mode) || entry.st.st_nlink != 1) continue;
            auto path = item.source.path + entry.suffix;
            file_version_t actual{};
            if (szpont_lversion(path.c_str(), &actual)) return fail(errno, tr("inspect merge source", "kontrola źródła scalania"));
            if (same(actual, entry.source)) continue;
            if (!same_object(actual, entry.source)) return fail(EAGAIN, tr("merge source replaced", "źródło scalania podmienione"));
            if (approved) {
                auto n = observed.size();
                if (n >= approved->size() || (*approved)[n].path != path || !same((*approved)[n].version, actual))
                    return fail(EAGAIN, tr("recheck merge changes", "sprawdź zmiany scalania ponownie"));
                struct stat st{};
                if (lstat(path.c_str(), &st)) return fail(errno, tr("inspect merge document", "kontrola dokumentu scalania"));
                if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_ino != actual.inode || !check(path, actual).ok)
                    return fail(EAGAIN, tr("merge document changed", "dokument scalania zmieniony"));
                entry.st = st;
                entry.source = actual;
            }
            observed.push_back({path, actual});
        }
    }
    if (approved && observed.size() != approved->size()) return fail(EAGAIN, tr("merge plan changed", "plan scalania zmieniony"));
    if (!approved) item.changed_leaves = std::move(observed);
    return ok();
}

// Inspect without changing the durable source binding. A chmod can change
// the version counter too. A fresh tree must be explicitly selected and
// validated again under the journal lock before replacing that binding.
Result review_pending(Progress &p, TransferLog &log, LogItem &item) {
    auto &plan = *item.plan;
    if (unstarted(item)) {
        Source parent;
        auto r = pin_parent(item.source.path, parent, plan.source_parent.version);
        if (!r.ok) return r;
        file_version_t actual{};
        if (szpont_lversion(item.source.path.c_str(), &actual)) return fail(errno, tr("inspect source", "kontrola źródła"));
        if (!plan.tree.empty() && same(actual, item.source.version)) {
            r = validate(p, plan.tree, item.source.path, false);
            if (!r.ok && r.error != EAGAIN) return r;
        }
        if (!same(actual, item.source.version) || plan.tree.empty() || !r.ok) {
            if (log.manifest) return fail(EAGAIN, tr("collection source changed", "źródło kolekcji zmienione"));
            auto candidate = std::make_shared<TransferPlan>();
            candidate->source_parent = parent;
            candidate->destination_parent = plan.destination_parent;
            r = snapshot(p, candidate->tree, item.source.path);
            if (!r.ok) return r;
            if (!same(actual, candidate->tree.front().source)) return fail(EAGAIN, tr("source changed during review", "źródło zmienione podczas przeglądu"));
            if (!same(actual, item.source.version) || !plan.tree.empty()) {
                item.replacement = std::move(candidate);
                return fail(EAGAIN, tr("source changed or previously unidentified · select to accept current contents", "źródło zmienione lub wcześniej nierozpoznane · zaznacz, aby przyjąć bieżącą zawartość"));
            }
            plan = std::move(*candidate);
        }
    }
    if (log.manifest && unstarted(item) && manifest_parent(*log.manifest, item.target).path != parent_of(item.target))
        return ok(); // The journaled parent will be created on resume.
    auto r = reconcile(p, log, item);
    if (!log.manifest && r.error == EAGAIN && !unstarted(item)) {
        auto checked = merge_changes(p, item);
        if (!checked.ok) return checked;
        if (!item.changed_leaves.empty()) return fail(EAGAIN, tr("pending merge files changed · select to accept", "zmienione pliki oczekujące na scalenie · zaznacz, aby przyjąć"));
    }
    if (r.ok && pending_item(log, item)) {
        if (needs_removal(log, item)) r = writable_folder(item.plan->source_parent.path);
        else r = transfer_access(p, item, log.operation == Operation::Move);
    }
    return r;
}

bool can_split(const TransferLog &log, const LogItem &item) {
    const auto &plan = *item.plan;
    return !log.split && !log.project && log.operation != Operation::Duplicate && log.items.size() < 32768 &&
        !plan.subset && !plan.continuation && !item.skipped && !item.removing && !plan.steps.empty() &&
        plan.steps.front().folder.filesystem && plan.unfinished() && !unstarted(item) &&
        std::none_of(plan.steps.begin(), plan.steps.end(), [](const auto &s) {
            return s.cleanup != Cleanup::Pending || (!s.done && !s.backup.empty());
        });
}

// Admission is a journal transition, not a publication. The next Resume
// revalidates the reviewed names, capacity and both destination identities.
Result split_merge(Progress &p, TransferLog &log, size_t index, const Request &request,
                   const PendingTransfer &choice) {
    auto &old = log.items[index];
    if (choice.target != old.target || !request.directory.filesystem) return fail(EAGAIN, tr("Recheck merge selection", "Sprawdź ponownie wybór scalania"));
    if (!choice.changed_leaves.empty()) {
        auto r = merge_changes(p, old, &choice.changed_leaves);
        if (!r.ok) return r;
    }
    auto r = reconcile(p, log, old);
    if (!r.ok) return r;
    if (!can_split(log, old)) return fail(EAGAIN, tr("Publication changed; recheck the transfer", "Publikacja zmieniona; sprawdź transfer"));
    TransferLog preview;
    auto &tail = preview.items.emplace_back();
    tail.source = old.source;
    tail.target = request.destination + (request.destination == "/" ? "" : "/") +
                  old.source.path.substr(old.source.path.rfind('/') + 1);
    if (!fits(tail.target) || reserved_trash_path(tail.target) ||
        same_object(request.directory, old.plan->destination_parent.version)) return fail(EINVAL, tr("Choose another folder", "Wybierz inny katalog"));
    for (const auto &item : log.items) {
        if (inside(tail.target, item.source.path) || inside(item.source.path, tail.target) ||
            inside(tail.target, item.target) || inside(item.target, tail.target))
            return fail(EINVAL, tr("Destination overlaps this transfer", "Cel pokrywa się z tym transferem"));
    }
    auto &plan = *tail.plan;
    plan.split_tail = true;
    plan.source_parent = old.plan->source_parent;
    r = pin_parent(tail.target, plan.destination_parent, request.directory);
    if (!r.ok) return r;
    if (!project_remaining(*old.plan, plan, false)) return fail(EAGAIN, tr("Recheck pending publications", "Sprawdź oczekujące publikacje"));
    Request review{Operation::Copy, {}, request.destination, {}, request.directory};
    review.preserve_conflicts = true;
    review.sources.push_back(tail.source);
    review.resume.push_back(tail.plan);
    r = plan_collection(p, review, preview, true);
    if (!r.ok) return r;
    if (tail.skipped || !plan.unfinished()) return fail(EINVAL, tr("No branches selected for continuation", "Nie wybrano gałęzi do kontynuacji"));
    preview.operation = log.operation;
    auto checked = guard_boot(preview, true);
    if (!checked.ok) return checked;
    // Recheck after interactive decisions. Only verified journal-owned
    // staging can be retired; never carry its inode or name across volumes.
    checked = reconcile(p, log, old);
    if (!checked.ok) return checked;
    if (!project_remaining(*old.plan, plan, true)) return fail(EAGAIN, tr("Recheck pending branches", "Sprawdź oczekujące gałęzie"));
    if (p.stop) return cancelled();
    log.split = index + 1;
    log.batch = true;
    old.plan->split_origin = true;
    if (preview.boot_cookie) log.boot_cookie = preview.boot_cookie;
    log.items.push_back(std::move(tail));
    checked = checkpoint(log);
    if (!checked.ok) return checked;
    r.report.push_back(tr("Continuation saved. Resume to publish only the pending branches.", "Zapisano kontynuację. Wznów, aby opublikować tylko oczekujące gałęzie."));
    return r;
}

// A saved split is also the retirement intent for the old staged prefix.
// At most one unlink can be ahead of the journal. Reconstruct its exact
// parent/link deltas before validating the next name, including on restart.
Result retire_split_stage(Progress &p, TransferLog &log) {
    auto &old = log.items[log.split - 1];
    auto &tree = old.plan->tree;
    for (auto &s : old.plan->steps) {
        if (s.done || !s.ready) continue;
        const auto &root = tree[s.index];
        const auto &folder = tree[root.parent].staged;
        Source parent;
        auto r = pin_parent(s.temporary, parent, folder);
        if (!r.ok) return r;
        while (s.ready) {
            if (p.stop) return cancelled();
            const bool scratch = !s.scratch.empty();
            size_t i = s.index + s.ready - !scratch;
            auto &e = tree[i];
            auto path = scratch ? s.scratch : s.temporary + e.suffix.substr(root.suffix.size());
            bool nested = !scratch && i != s.index;
            auto &container = tree[e.parent].staged;
            const auto epoch = szpont_tree_epoch();
            Source pinned;
            r = pin_parent(path, pinned, nested ? container : folder);
            if (!r.ok) return r;
            file_version_t actual{};
            if (!szpont_lversion(path.c_str(), &actual)) {
                if (!same(actual, e.staged) || (nested && !same(container, pinned.version)))
                    return fail(EAGAIN, tr("Temporary branch changed; recheck staging", "Gałąź tymczasowa zmieniona; sprawdź przygotowanie"));
                if (szpont_publish_tree(path.c_str(), nullptr, &e.staged, &pinned.version, epoch))
                    return fail(errno, tr("Retire temporary branch", "Usuń gałąź tymczasową"));
            } else if (errno != ENOENT) return fail(errno, tr("Inspect temporary branch", "Sprawdź gałąź tymczasową"));
            if (nested) ++container.changes;
            r = sync_folder(pinned.path, pinned.version);
            if (!r.ok) return r;
            if (S_ISREG(e.st.st_mode) && e.st.st_nlink > 1) {
                advance_copies(log, e, e.staged);
                for (size_t j = s.index; j < i; ++j)
                    if (same(tree[j].staged, e.staged)) ++tree[j].staged.changes;
            }
            e.staged = {};
            e.staged_owner = i;
            if (scratch) s.scratch.clear();
            else --s.ready;
            s.finalized = 0;
            if (!s.ready) s.temporary.clear();
            r = checkpoint(log);
            if (!r.ok) return r;
        }
    }
    return ok();
}

Result recovery_report(TransferLog &log, Result r) {
    r.project_recovery = log.project;
    r.recovery = {log.id, log.revision, 0, log.project ? tr("Project", "Projekt") : log.operation == Operation::Move ? tr("Move", "Przenieś") : tr("Copy", "Kopiuj")};
    if (!r.ok) r.report.insert(r.report.begin(), (r.conflict ? tr("Conflict: ", "Konflikt: ") : "") + r.detail);
    r.detail = tr("Interrupted transfer · ", "Przerwany transfer · ") + r.recovery.label;
    for (const auto &item : log.items) {
        if (item.skipped) continue;
        auto &plan = *item.plan;
        const bool split = can_split(log, item);
        if ((log.batch || split) && pending_item(log, item)) {
            PendingTransfer row{item.source, item.target, item.issue};
            row.split_merge = split;
            row.redirectable = !log.manifest && (split || (log.operation != Operation::Duplicate && unstarted(item) && !plan.split_tail));
            row.selected = r.ok && row.issue.empty();
            row.replacement = item.replacement;
            row.changed_leaves = item.changed_leaves;
            row.changed = row.replacement || !row.changed_leaves.empty();
            if (row.replacement) row.source.version = row.replacement->tree.front().source;
            for (const auto &leaf : row.changed_leaves) r.report.push_back(tr("Changed: ", "Zmieniono: ") + encode_path(leaf.path));
            if (row.issue.empty() && plan.deferred) row.issue = plan.deferred == ENOSPC ?
                tr("Deferred by selection", "Odłożono zgodnie z wyborem") : error_text(plan.deferred);
            r.pending_transfers.push_back(std::move(row));
        }
        r.report.push_back(encode_path(item.source.path) + " → " + encode_path(item.target));
        if (plan.split_origin) r.report.push_back(tr("Pending branches redirected to ", "Oczekujące gałęzie przekierowano do ") + encode_path(log.items.back().target));
        if (plan.split_tail) r.report.push_back(tr("Continuation of ", "Kontynuacja ") + encode_path(log.items[log.split - 1].target));
        if (plan.continuation && plan.steps.empty()) {
            std::set<std::string> shared;
            for (const auto &e : log.items.front().plan->tree) if (e.shared_parent) shared.insert(e.suffix);
            for (const auto &e : plan.tree) if (!shared.count(e.suffix) && shared.count(plan.tree[e.parent].suffix))
                r.report.push_back(tr("Deferred: ", "Odłożono: ") + encode_path(e.suffix));
        }
        if (plan.steps.empty()) r.report.push_back(tr("Not started", "Nie rozpoczęto"));
        for (auto &s : plan.steps) {
            if (plan.split_origin && !s.done && !s.skipped && !s.folder.filesystem) {
                if (s.ready) r.report.push_back(tr("Staged for cleanup: ", "Przygotowano do usunięcia: ") + encode_path(s.temporary));
                continue;
            }
            if (s.folder.filesystem) {
                if (s.cleanup == Cleanup::Removed) ++r.recovery.count;
                continue;
            }
            if (s.review_target) {
                r.recovery_review = !log.project;
                r.report.push_back((log.project ? tr("Free the project name before resuming: ", "Przed wznowieniem zwolnij nazwę projektu: ") :
                    tr("Destination changed; review before continuing: ", "Cel zmieniony; sprawdź przed kontynuacją: ")) + item.target + plan.tree[s.index].suffix);
            }
            if (s.protected_target) {
                ++r.recovery.count;
                r.report.push_back(tr("Protected document: ", "Chroniony dokument: ") + encode_path(s.backup));
            }
            if (s.done && (!s.replace.filesystem || s.protected_target)) ++r.recovery.count;
            auto state = publication_state(s);
            r.report.push_back(std::string(state == PublicationState::NeedsSync ? tr("Sync required: ", "Wymagana synchronizacja: ") :
                state == PublicationState::Ambiguous ? tr("Unconfirmed: ", "Niepotwierdzone: ") : s.done ? tr("Published: ", "Opublikowano: ") :
                s.skipped ? tr("Skipped: ", "Pominięto: ") : tr("Pending: ", "Oczekuje: ")) + branch_path(item, s));
            if (!s.done && s.ready) r.report.push_back(tr("Staged: ", "Przygotowano: ") + std::to_string(s.ready) + "/" + std::to_string(s.end - s.index));
            if (!s.done && !s.temporary.empty()) r.report.push_back(tr("Temporary path: ", "Ścieżka tymczasowa: ") + s.temporary);
            if (!s.scratch.empty()) r.report.push_back(tr("Temporary document: ", "Dokument tymczasowy: ") + s.scratch);
            if ((split || plan.split_tail) && !s.done && !s.skipped) {
                for (size_t i = s.index; i < s.end; ++i)
                    r.report.push_back(std::string(i - s.index < s.ready ? tr("  staged ", "  przygotowano ") : "  + ") +
                        encode_path(plan.tree[i].suffix) + " · " + std::to_string(payload(plan.tree[i])) + " B");
            }
        }
        if (needs_removal(log, item)) {
            const auto remaining = item.removing ? item.remaining : plan.tree.size();
            r.report.push_back(tr("Verify published data before source removal: ", "Sprawdź publikację przed usunięciem źródła: ") + std::to_string(remaining) +
                               "/" + std::to_string(plan.tree.size()) + tr(" entries left.", " wpisów pozostało."));
        }
    }
    r.report.push_back(tr("Discard removes the recovery record only. Published files stay in place.", "Odrzucenie usuwa tylko zapis odzyskiwania. Opublikowane pliki pozostaną."));
    return r;
}

Result transfer_journal(Progress &p, Request &request, UndoJournal &journal) {
    auto &log = journal.active;
    const auto op = request.operation;
    const bool inspect = op == Operation::History;
    const bool rollback = op == Operation::Rollback;
    const bool discard = op == Operation::Discard;
    const bool resume = op == Operation::Resume || !request.resume.empty();
    const bool recovering = log.id != 0;
    if (inspect || rollback || discard || resume) {
        if (!recovering || (!inspect && (request.history_entry.id != log.id || request.history_entry.revision != log.revision)))
            return fail(EAGAIN, tr("Transfer changed; reopen Undo history", "Transfer zmieniony; otwórz historię cofania ponownie"));
    } else if (recovering) return fail(EBUSY, tr("Interrupted transfer pending; open Undo history", "Przerwany transfer oczekuje; otwórz historię cofania"));

    // Discard is purely a journal transition, even for an offline volume or
    // a path now occupied by someone else's files. Never walk those paths.
    if (discard) {
        if (!p.commit()) return cancelled();
        auto saved = promote(log, true);
        if (saved.ok) saved.detail = tr("Recovery record discarded.", "Odrzucono zapis odzyskiwania.");
        return saved;
    }

    auto pending = [&] {
        return std::any_of(log.items.begin(), log.items.end(), [&](auto &item) { return pending_item(log, item); });
    };
    auto r = ok();
    if (recovering) {
        if ((log.project || log.manifest) && request.redirected) return fail(EINVAL, tr("cannot redirect a project", "nie można przekierować projektu"));
        r = guard_boot(log, false);
        if (r.ok && log.manifest && !rollback) r = manifest_roots(*log.manifest, false);
        if (r.ok) r = reconcile_links(log);
        if (r.ok && log.split && !inspect) r = retire_split_stage(p, log);
        if (log.error) return r;
        if (!r.ok) return recovery_report(log, std::move(r));
        std::map<std::string, const PendingTransfer *> selected;
        const bool selective = op == Operation::Resume && (log.batch || !request.pending_transfers.empty());
        if (selective) {
            for (auto &row : request.pending_transfers)
                if (row.selected) selected.emplace(row.source.path, &row);
            if (selected.empty()) return recovery_report(log, fail(EINVAL, tr("Select pending documents first", "Najpierw wybierz oczekujące dokumenty")));
            for (size_t i = 0; i < log.items.size(); ++i) {
                auto &item = log.items[i];
                auto it = selected.find(item.source.path);
                if (it == selected.end()) continue;
                if (item.plan->split_tail && selected.size() != 1)
                    return recovery_report(log, fail(EINVAL, tr("Resume the continuation separately", "Wznów kontynuację osobno")));
                if (!request.redirected || !can_split(log, item)) continue;
                if (selected.size() != 1) return recovery_report(log, fail(EINVAL, tr("Redirect one merge at a time", "Przekieruj jedno scalanie naraz")));
                r = split_merge(p, log, i, request, *it->second);
                if (log.error) return r;
                auto report = recovery_report(log, std::move(r));
                if (report.ok) for (auto &row : report.pending_transfers) row.selected = row.target == log.items.back().target;
                return report;
            }
        }
        if (log.manifest && resume) {
            for (const auto &item : log.items) {
                if (!unstarted(item) || (selective && !selected.count(item.source.path))) continue;
                Source parent;
                r = pin_parent(item.source.path, parent, item.plan->source_parent.version);
                if (r.ok) r = validate(p, item.plan->tree, item.source.path, false);
                if (!r.ok) return recovery_report(log, std::move(r));
            }
            r = manifest_folders(p, log, true);
            if (!r.ok) return recovery_report(log, std::move(r));
        }
        for (auto &item : log.items) {
            if (item.skipped) continue;
            if (item.plan->continuation && !item.plan->tree.front().staged.filesystem) continue;
            if (item.plan->subset && log.items.back().plan->tree.front().staged.filesystem) {
                // Subsequent merges may change shared directory counters,
                // but never the identity or contents of a published branch.
                for (const auto &s : item.plan->steps) {
                    if (!s.done && !s.folder.filesystem) continue;
                    for (size_t i = s.index; i < (s.folder.filesystem ? s.index + 1 : s.end); ++i) {
                        if (p.stop) return cancelled();
                        const auto &e = item.plan->tree[i];
                        auto path = item.target + e.destination_suffix();
                        file_version_t actual{};
                        if (szpont_lversion(path.c_str(), &actual) ||
                            !(e.shared_parent || s.folder.filesystem ? same_object(actual, e.staged) : same(actual, e.staged)))
                            return recovery_report(log, fail(EAGAIN, (tr("Published branch changed: ", "Opublikowana gałąź zmieniona: ") + encode_path(path)).c_str()));
                    }
                }
                continue;
            }
            if (rollback && (unstarted(item) || (item.plan->continuation && item.plan->steps.empty()))) continue;
            if (inspect && (log.batch || can_split(log, item)) && pending_item(log, item)) {
                auto checked = review_pending(p, log, item);
                if (p.stop) return cancelled();
                if (!checked.ok && !pending_item(log, item)) return recovery_report(log, std::move(checked));
                if (!checked.ok) item.issue = checked.detail;
                else item.plan->deferred = 0;
                continue;
            }
            if (selective && pending_item(log, item)) {
                auto it = selected.find(item.source.path);
                if (it == selected.end()) continue;
                auto &choice = *it->second;
                if (choice.target != item.target) return fail(EAGAIN, tr("Recheck transfer destinations", "Sprawdź cele transferu"));
                if (!choice.changed_leaves.empty()) {
                    r = merge_changes(p, item, &choice.changed_leaves);
                    if (!r.ok) return recovery_report(log, std::move(r));
                    if (item.plan->split_tail) {
                        // Keep the source version used for the joint removal
                        // identical to the explicitly approved projection.
                        std::map<std::string, const Entry *> updates;
                        for (auto &e : item.plan->tree) updates.emplace(e.suffix, &e);
                        for (auto &e : log.items[log.split - 1].plan->tree) {
                            auto it = updates.find(e.suffix);
                            if (it == updates.end()) continue;
                            e.source = it->second->source;
                            e.st = it->second->st;
                        }
                    }
                }
                if (choice.replacement) {
                    if (!unstarted(item) || choice.replacement->tree.empty() ||
                        !same(choice.source.version, choice.replacement->tree.front().source))
                        return fail(EAGAIN, tr("Recheck changed source", "Sprawdź zmienione źródło"));
                    item.source = choice.source;
                    item.plan = std::make_shared<TransferPlan>(*choice.replacement);
                }
                auto &plan = *item.plan;
                if (request.redirected) {
                    if (!unstarted(item)) return fail(EAGAIN, tr("Recheck branch publication state", "Sprawdź stan publikacji gałęzi"));
                    auto dst = request.destination + (request.destination == "/" ? "" : "/") +
                               item.source.path.substr(item.source.path.find_last_of('/') + 1);
                    if (!fits(dst) || reserved_trash_path(dst) || std::any_of(log.items.begin(), log.items.end(),
                        [&](const auto &other) { return inside(request.destination, other.source.path); }))
                        return fail(EINVAL, tr("Invalid destination for selection", "Błędny cel dla zaznaczenia"));
                    r = pin_parent(dst, plan.destination_parent, request.directory);
                    if (!r.ok) return r;
                    item.target = dst;
                    plan.steps.clear();
                }
                if (plan.tree.empty()) {
                    Source parent;
                    r = pin_parent(item.source.path, parent, plan.source_parent.version);
                    if (r.ok) r = check(item.source.path, item.source.version);
                    if (r.ok) r = snapshot(p, plan.tree, item.source.path);
                    if (!r.ok) return recovery_report(log, std::move(r));
                    plan.source_parent = parent;
                }
                plan.deferred = 0;
            }
            auto checked = reconcile(p, log, item, rollback);
            if (!checked.ok) {
                checked.detail += ": " + item.source.path + " → " + item.target;
                return recovery_report(log, std::move(checked));
            }
            if (rollback && item.removing && item.remaining && (item.plan->split_origin || item.remaining < item.plan->tree.size()))
                return fail(EAGAIN, tr("Partial source removal; resume before undo", "Źródło częściowo usunięte; wznów przed cofnięciem"));
        }
        if (!rollback && activate_branches(log)) {
            r = checkpoint(log);
            return recovery_report(log, std::move(r));
        }
        if (inspect && pending()) return recovery_report(log, ok());
        // Reconciliation may have confirmed an ambiguous rename.
        log.copies.clear();
        for (auto &item : log.items)
            for (auto &s : item.plan->steps) index_copies(log, item, s);
        if (rollback || !pending()) {
            if (!p.commit()) return cancelled();
            if (rollback && log.manifest) {
                r = abandon_manifest_folder(log);
                if (!r.ok) return r;
            }
            if (rollback) for (auto &item : log.items) for (auto &s : item.plan->steps) {
                r = abandon_stage(p, log, *item.plan, s);
                if (!r.ok) return r;
            }
            auto id = log.id;
            r = promote(log, false);
            if (!r.ok) return r;
            r.detail = tr("Transfer recorded.", "Zapisano transfer.");
            // Publish the transition first. Even a crash in undo can never
            // make the original transfer runnable again.
            if (rollback && !journal.groups.empty() && journal.groups.back().id == id) {
                auto &group = journal.groups.back();
                r = undo_group(p, group.transfers);
                group.transfers = std::move(r.receipts);
                if (group.transfers.empty()) journal.groups.pop_back();
                else ++group.revision;
                auto saved = journal.save();
                if (!saved.ok) { log.error = saved.error; return saved; }
            }
            return r;
        }
        p.log = &log;
        Request next{log.operation, {}, {}};
        next.manifest = log.manifest;
        std::vector<LogItem *> removals;
        for (auto &item : log.items) {
            next.protected_sources.push_back(item.source.path);
            if (item.plan->has_publications())
                next.protected_sources.push_back(branch_path(item, item.plan->steps.front()));
            if (!pending_item(log, item) || (selective && !selected.count(item.source.path))) continue;
            if (needs_removal(log, item)) {
                removals.push_back(&item);
                continue;
            }
            auto &plan = *item.plan;
            if (plan.split_tail) {
                // Publication is always staged, even if the new destination
                // is on the source volume. Removal spans both manifests.
                next.operation = Operation::Copy;
                next.preserve_conflicts = true;
            }
            if (request.redirected && !selective) {
                if (!unstarted(item))
                    return fail(EAGAIN, tr("cannot redirect a staged or partially published transfer", "nie można przekierować przygotowanego lub częściowo opublikowanego transferu"));
                item.target = request.destination;
                if (log.batch) item.target += (item.target == "/" ? "" : "/") +
                    item.source.path.substr(item.source.path.find_last_of('/') + 1);
                plan.steps.clear();
                r = pin_parent(item.target, plan.destination_parent, request.directory);
                if (!r.ok) return r;
                log.operation = next.operation = request.operation;
            }
            if (!log.manifest && !next.sources.empty() && next.destination != plan.destination_parent.path)
                return recovery_report(log, fail(EINVAL, tr("Select one destination folder at a time", "Wybierz jeden katalog docelowy naraz")));
            next.directory = log.manifest ? log.manifest->destination.version : plan.destination_parent.version;
            next.destination = log.manifest ? log.manifest->destination.path : log.batch ? plan.destination_parent.path : item.target;
            if (log.batch) next.sources.push_back(item.source);
            else { next.source = item.source.path; next.version = item.source.version; }
            next.resume.push_back(plan.steps.empty() && !plan.continuation ? nullptr : item.plan);
        }
        if (!next.sources.empty()) {
            auto checked = plan_collection(p, next, log, true);
            if (!checked.ok) return recovery_report(log, std::move(checked));
        }
        if (request.redirected || selective) {
            r = guard_boot(log, true);
            if (!r.ok) return r;
        }
        for (auto item : removals) {
            r = resume_removal(p, log, *item);
            if (!r.ok) return log.error ? r : recovery_report(log, std::move(r));
            r.published = true;
        }
        if (!next.resume.empty()) {
            p.count = next.sources.size();
            r = execute(p, next);
            if (next.preserve_conflicts && log.operation == Operation::Move) {
                r.published_paths.clear();
                r.source_retained = true;
                auto &tail = log.items.back();
                if (r.ok && needs_removal(log, tail)) {
                    auto removed = resume_removal(p, log, tail);
                    if (!removed.ok) return log.error ? removed : recovery_report(log, std::move(removed));
                    r.source_retained = false;
                }
            }
        }
    } else {
        r = begin_transfer(p, request, log);
        if (!r.ok && log.manifest && log.revision && !log.error) return recovery_report(log, std::move(r));
        if (!r.ok) return r;
        p.log = &log;
        r = execute(p, request);
    }
    p.log = nullptr;
    if (!log.error && !r.cleanup_failed && !r.sync_failed && r.ok && activate_branches(log)) {
        auto saved = checkpoint(log);
        if (!saved.ok) return saved;
    }
    r.receipts.clear();
    if (log.batch || can_split(log, log.items.front())) r.remaining.reset(); // Rebuild selection from durable states.
    if (r.remaining) {
        r.remaining->history_entry = {log.id, log.revision, 0, {}};
        // A retained move is still pending even if the per-attempt result
        // already counts its destination as published.
        for (const auto &item : log.items)
            if (needs_removal(log, item)) r.remaining->can_redirect = false;
    }
    // Failed writes (including late fsync errors) leave the last on-disk
    // envelope authoritative. Never follow them with a speculative save.
    if (log.error || r.sync_failed || r.cleanup_failed || (r.error && (r.published || r.error != EEXIST)) || pending()) {
        const bool subset = r.ok && (log.items.front().plan->subset || (!recovering &&
            std::any_of(request.held.begin(), request.held.end(), [](bool held) { return held; })));
        if (!recovering && !log.batch && !r.published && r.error == EEXIST && !r.cleanup_failed && !log.error &&
            !log.items.front().plan->local_merge(log.operation == Operation::Move) &&
            (!log.project || !log.items.front().plan->steps.front().ready)) {
            auto saved = promote(log, true);
            if (!saved.ok) return saved;
            return r;
        }
        if (log.error || r.sync_failed || r.cleanup_failed) r.remaining.reset();
        if (log.error) { r.error = log.error; r.detail = tr("Transfer checkpoint failed: ", "Błąd zapisu postępu transferu: ") + std::string(error_text(log.error)); }
        r.ok = false;
        if (!log.error && !r.remaining && !r.cleanup_failed) {
            auto report = recovery_report(log, std::move(r));
            if (subset) report.detail = tr("Subset complete · pending in Undo history: ", "Część ukończona · oczekuje w historii cofania: ") + std::to_string(report.pending_transfers.size());
            return report;
        }
        r.report.push_back(tr("Open Undo history to review the interrupted transfer.", "Otwórz historię cofania, aby sprawdzić przerwany transfer."));
        return r;
    }
    p.phase = Phase::Syncing;
    auto saved = promote(log, false);
    if (!saved.ok) {
        r.ok = false;
        r.error = saved.error;
        r.detail = tr("Undo history not confirmed: ", "Historia cofania niepotwierdzona: ") + saved.detail;
        r.report.push_back(r.detail);
    } else if (recovering && r.detail.empty()) r.detail = tr("Transfer complete.", "Transfer zakończony.");
    return r;
}
