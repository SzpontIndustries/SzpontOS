#pragma once

// One account-wide writer. The marker revision is also the authority for a
// decision made while the worker lock was released for user interaction.
struct PickerExportRecovery : protected PickerJournal {
    using Plan = PickerExportPlan;
    using Documents = PickerCollections::Documents;
    // Up to 4096 distinct approvals (including aliases) plus the hit stream.
    static constexpr size_t max_journal = 3 * PickerCollections::max_bytes;
    const bool copy;
    bool streaming{};
    explicit PickerExportRecovery(const PickerViewProfile &p, bool working_copy = false)
        : PickerJournal(p, (working_copy ? "file-picker-copy-" : "file-picker-export-") + std::to_string(p.account)),
          copy(working_copy) {}

    bool pending() const { return profile.attached() && !matches(marker, {}); }

    std::string stage_prefix(const Plan &p) const {
        auto leaf = p.target.rfind('/') + 1;
        if (copy) return p.target.compare(leaf, 3, ".wc") ? ".wc" : ".wp";
        return p.target[leaf] == '.' ? "_fp" : ".fp";
    }

    bool process(PickerCollections::Codec &c, Plan &p, Documents &docs) {
        constexpr uint64_t files = 0x315850454b505a53ULL, positions = 0x325850454b505a53ULL;
        constexpr uint64_t versioned = 0x335850454b505a53ULL;
        constexpr uint64_t extended = 0x345850454b505a53ULL;
        constexpr uint64_t document = 0x315950434b505a53ULL;
        uint64_t tag = copy ? document : p.source.from_collection || p.portable ? extended :
                       p.source.versioned ? versioned : p.source.report ? positions : files;
        uint64_t uid = profile.account, phase = p.phase, relative = !p.base.empty();
        uint64_t skip = p.skip, n = docs.size();
        auto home = profile.pinned;
        if (!c.number(tag) || (copy ? tag != document : tag != files && tag != positions && tag != versioned && tag != extended) || !c.number(uid) || uid != profile.account ||
            !c.version(home) || !PickerIdentity::same(home, profile.pinned) ||
            !c.number(phase) || phase > Plan::Installed || !c.text(p.target, 255, true) ||
            !CollectionRelocation::safe(p.target) || p.target == "/" || !c.version(p.parent) ||
            !p.parent.filesystem || PickerIdentity::same(p.parent, home) || !c.version(p.destination) ||
            !c.version(p.catalogue) || !c.number(relative) || relative > 1 ||
            (relative && (!c.text(p.base, 255, true) || !CollectionRelocation::safe(p.base) || !c.version(p.root))) ||
            !c.number(skip) || skip > 1 || !c.number(n) || !n ||
            n > (tag != files ? PickerCollectionImport::max_hits : FilePicker::collection_limit)) return false;
        if (copy) {
            uint64_t partial = streaming;
            if (n != 1 || relative || skip || p.destination.filesystem || p.catalogue.filesystem ||
                !c.number(partial) || partial > 1 || (partial && phase != Plan::Prepared)) return false;
            streaming = partial;
        }
        p.source.report = !copy && tag != files;
        if (tag == extended) {
            uint64_t flags = p.source.from_collection | (p.source.versioned << 1) | (p.portable << 2);
            if (!c.number(flags) || flags > 7 || (!(flags & 1) && flags != 6) ||
                ((flags & 4) && !(flags & 2))) return false;
            p.source.from_collection = flags & 1;
            p.source.versioned = flags & 2;
            p.portable = flags & 4;
        } else p.source.versioned = tag == versioned;
        p.phase = Plan::Phase(phase);
        p.skip = skip;
        if (phase != Plan::Planned) {
            if (!c.version(p.staged) || p.staged.filesystem != p.parent.filesystem ||
                PickerIdentity::same(p.destination, p.staged) || !c.text(p.temporary, 255, true)) return false;
            auto prefix = join_path(parent_dir(p.target), stage_prefix(p));
            if (p.temporary.size() != prefix.size() + 6 || p.temporary.compare(0, prefix.size(), prefix) ||
                !CollectionRelocation::safe(p.temporary) || parent_dir(p.temporary) != parent_dir(p.target)) return false;
        }
        if (!c.reading && p.records.size() != n) return false;
        docs.resize(n);
        p.records.resize(n);
        size_t count = 0;
        for (size_t i = 0; i < n; ++i) {
            auto &doc = docs[i];
            uint64_t included = !p.records[i].empty();
            if (!c.text(doc.path, 255, true) || doc.path.front() != '/' || doc.path.back() == '/' ||
                doc.path == p.target || !c.identity(doc.approved.file, S_IFREG) ||
                !c.identity(doc.approved.parent, S_IFDIR) || !c.number(included) || included > 1 ||
                (!included && !skip)) return false;
            if (copy && (!doc.approved.file.object.filesystem || !doc.approved.parent.object.filesystem ||
                doc.path == p.temporary || p.temporary == p.target || PickerIdentity::same(doc.approved.file.object, p.staged))) return false;
            if (!included) continue;
            if (relative && !CollectionRelocation::below(doc.path, p.base)) return false;
            auto record = relative ? doc.path.substr(p.base.size() + (p.base != "/")) : doc.path;
            if (c.reading) p.records[i] = record;
            if (p.records[i] != record) return false;
            ++count;
        }
        if (c.reading) p.count = count;
        if (p.source.report) {
            auto &src = p.source;
            uint64_t hits = src.export_hits.size();
            if (skip || !PickerCollectionImport::positions(p.target)) return false;
            if (!src.from_collection && (p.catalogue.filesystem || !c.text(src.source, 255, true) ||
                !CollectionRelocation::safe(src.source) || src.source == p.target ||
                !c.version(src.version) || !src.version.filesystem || PickerIdentity::same(src.version, p.destination) ||
                !c.identity(src.source_parent, S_IFDIR))) return false;
            if (!c.number(hits) || !hits || hits > PickerCollectionImport::max_hits) return false;
            src.export_hits.resize(hits);
            for (auto &hit : src.export_hits) {
                uint64_t index = hit.document;
                if (!c.number(index) || index >= n || !c.text(hit.line, PickerCollectionImport::max_report_bytes) ||
                    !c.text(hit.column, PickerCollectionImport::max_report_bytes)) return false;
                hit.document = index;
                if (src.versioned && (!c.text(hit.metadata, 77) || !hit.parse_metadata() ||
                    !picker_revision(hit.expected, docs[index].approved.file.object))) return false;
            }
            if (p.measure_report()) return false;
        }
        uint64_t digest = 14695981039346656037ULL;
        for (size_t i = 0; i < (c.reading ? c.pos : c.bytes.size()); ++i)
            digest = (digest ^ (unsigned char)c.bytes[i]) * 1099511628211ULL;
        uint64_t checksum = digest;
        return count && count == p.count && c.number(checksum) && checksum == digest &&
               (!c.reading || c.pos == c.bytes.size()) && c.bytes.size() <= (p.source.report ? max_journal : PickerCollections::max_bytes);
    }

    ProfileRead load(Plan &p, Documents &docs) {
        if (!profile.attached() || journal.open_locked(true) != ProfileRead::Loaded || !profile.attached())
            return ProfileRead::Unreadable;
        return journal.snapshot([&](int fd, const std::string &) {
            struct stat st{};
            if (!owned(fd) || fstat(fd, &st) || st.st_size <= 0 || size_t(st.st_size) > max_journal ||
                fversion(fd, &intent) || !intent.filesystem) return false;
            PickerCollections::Codec c;
            c.reading = true;
            c.bytes.resize(st.st_size);
            for (size_t at = 0; at < c.bytes.size();) {
                auto got = read(fd, c.bytes.data() + at, c.bytes.size() - at);
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0) return false;
                at += got;
            }
            if (!process(c, p, docs)) return false;
            p.ticket = intent;
            return true;
        });
    }

    bool store(Plan &p, Documents &docs) {
        PickerCollections::Codec c;
        if (!process(c, p, docs)) return false;
        file_version_t prepared{};
        std::string error;
        auto result = journal.publish([&](FILE *out) { return fwrite(c.bytes.data(), 1, c.bytes.size(), out) == c.bytes.size(); },
            [&](const std::string &dest, int fd) {
                return dest == marker && profile.attached() && owned(fd) && !fversion(fd, &prepared);
            }, error);
        if (!prepared.filesystem || !matches(marker, prepared)) return false;
        p.ticket = intent = prepared;
        // Refresh ProfileFile's CAS base without releasing the account lock.
        return result == ProfileSave::Saved && journal.snapshot([&](int fd, const std::string &) {
            file_version_t now{};
            return owned(fd) && !fversion(fd, &now) && picker_revision(now, intent);
        }) == ProfileRead::Loaded;
    }

    // A crash can leave Prepared on disk after the rename. Only the exact
    // staged revision at the destination proves that publication completed.
    bool reconcile(Plan &p) const {
        auto folder = parent_dir(p.target);
        for (int i = 0; i < 4; ++i) {
            auto epoch = szpont_tree_epoch();
            file_version_t now{};
            if (!profile.attached() || !matches(marker, intent) || CollectionRelocation::directories(folder) ||
                szpont_lversion(folder.c_str(), &now) || !PickerIdentity::same(now, p.parent)) return false;
            bool installed = p.phase != Plan::Planned && matches(p.target, p.staged) && matches(p.temporary, {});
            bool original = p.phase != Plan::Installed && matches(p.target, p.destination) &&
                            (p.phase == Plan::Planned || matches(p.temporary, p.staged));
            if (epoch != szpont_tree_epoch()) continue;
            if (installed) p.phase = Plan::Installed;
            return installed || original;
        }
        return false;
    }

    int retire() {
        record.parent = profile.pinned;
        if (!change(marker, intent, false)) return EAGAIN;
        Plan::Stage guard;
        guard.dir = ::open(profile.directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        file_version_t held{};
        if (guard.dir < 0 || fversion(guard.dir, &held)) return errno;
        return PickerIdentity::same(held, profile.pinned) ? Plan::sync(guard.dir) : EAGAIN;
    }

    int finish(Plan &p) {
        Plan::Stage guard;
        guard.dir = ::open(parent_dir(p.target).c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        file_version_t held{};
        if (guard.dir < 0 || fversion(guard.dir, &held)) return errno;
        if (!PickerIdentity::same(held, p.parent) || !reconcile(p)) return EAGAIN;
        if (int error = Plan::sync(guard.dir)) return error;
        return reconcile(p) ? retire() : EAGAIN;
    }

    static int remove_stage(const Plan &old) {
        if (old.phase != Plan::Prepared) return 0;
        auto epoch = szpont_tree_epoch();
        auto folder = parent_dir(old.target);
        file_version_t now{};
        if (CollectionRelocation::directories(folder) || szpont_lversion(folder.c_str(), &now) ||
            !PickerIdentity::same(now, old.parent)) return EAGAIN;
        return szpont_publish_sibling(old.temporary.c_str(), nullptr, &old.staged, nullptr, &now, epoch) ? errno : 0;
    }

    template<class Verify>
    int run(Plan &p, Documents &docs, std::vector<CollectionIssue> &issues, Verify verify) {
        if (p.request == Plan::Preview && !p.ticket.filesystem && !pending())
            return p.validate(profile, docs, issues, verify);
        Plan old;
        Documents saved;
        auto state = load(old, saved);
        if (state == ProfileRead::Loaded) {
            old.conflict = !reconcile(old);
            if (p.request == Plan::Review || !picker_revision(p.ticket, old.ticket)) {
                p = old;
                p.request = Plan::Review;
                docs = std::move(saved);
                return 0;
            }
            if (p.request == Plan::Discard) {
                if (!old.conflict) {
                    if (int error = remove_stage(old)) return error;
                }
                return retire();
            }
            // Planned has never authorized a rename. Even if its directory
            // disappeared, a fresh preview may pin a different destination.
            if (old.conflict && (old.phase != Plan::Planned || p.target == old.target ||
                                 parent_dir(p.target) == parent_dir(old.target))) return EAGAIN;
            if (p.request == Plan::Sync) {
                if (old.phase != Plan::Installed) return EAGAIN;
                p.source = old.source;
                p.count = old.count;
                p.published = true;
                return finish(old);
            }
            if (old.phase == Plan::Installed || p.target == old.temporary) return EAGAIN;
            docs = std::move(saved);
            if (p.request == Plan::Preview) {
                auto next = p.target;
                p = old;
                if (next != old.target) {
                    p.target = next;
                    p.phase = Plan::Planned;
                    if (int error = p.inspect(profile, docs)) return error;
                    if (!PickerIdentity::same(p.root, old.root)) return EAGAIN;
                }
            }
            if (p.records != old.records || p.base != old.base || !picker_revision(p.catalogue, old.catalogue)) return EAGAIN;
            if (p.portable != old.portable || p.source.from_collection != old.source.from_collection ||
                p.source.report != old.source.report || p.source.export_hits != old.source.export_hits) return EAGAIN;
            p.source = old.source;
            p.writing = true;
        } else if (state == ProfileRead::Unreadable) return EACCES;
        else if (state != ProfileRead::Missing || p.ticket.filesystem || p.request != Plan::Publish) return EAGAIN;

        if (int error = p.validate(profile, docs, issues, verify)) return error;
        if (p.request == Plan::Preview) {
            for (size_t i = 0; i < docs.size(); ++i)
                if (p.records[i].empty()) issues[i].reason = picker_text("Skipped by approved plan");
            return 0;
        }
        Plan::Stage stage;
        if (old.phase == Plan::Prepared && p.target == old.target) {
            // The staged revision already occupies space. Reuse it even if
            // there is no room for a second copy on the destination volume.
            p.temporary = old.temporary;
            p.staged = old.staged;
            stage.dir = ::open(parent_dir(p.target).c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (stage.dir < 0) return errno;
        } else {
            p.phase = Plan::Planned;
            p.temporary.clear();
            p.staged = {};
            if (!store(p, docs)) return EIO;
            if (int error = remove_stage(old)) return error;
            if (int error = stage.prepare(p)) return error;
            if (int error = Plan::sync(stage.dir)) return error;
            p.phase = Plan::Prepared;
            p.temporary = stage.name;
            p.staged = stage.token;
            auto previous = intent;
            bool durable = store(p, docs);
            if (!picker_revision(previous, intent)) stage.name.clear(); // journal owns cleanup
            if (!durable) return EIO;
        }
        // Journal writes themselves change the tree epoch. Start a fresh
        // verification pass only after the prepared marker is durable.
        auto epoch = szpont_tree_epoch();
        if (!profile.attached() || !matches(marker, intent)) return EAGAIN;
        if (int error = p.validate(profile, docs, issues, verify)) return error;
        file_version_t held{};
        if (fversion(stage.dir, &held)) return errno;
        if (!picker_revision(p.parent, held)) return EAGAIN;
        if (szpont_publish_sibling(p.temporary.c_str(), p.target.c_str(), &p.staged,
                p.destination.filesystem ? &p.destination : nullptr, &held, epoch)) return errno;
        p.published = true;
        p.phase = Plan::Installed;
        store(p, docs); // Prepared also proves installation if this update failed.
        return finish(p);
    }
};
