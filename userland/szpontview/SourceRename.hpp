#pragma once

// Included by Collection.cpp. The intent is immutable: each synced directory
// entry is also the progress record. An exact version can be at its original,
// staging or final name, even after a crash between rename and fsync.
struct ImageViewerWindow::SourceRename {
    struct Row {
        size_t slot;
        std::string target, stage, location;
        Message issue;
    };
    Session before, after;
    std::vector<Row> rows;
    file_version_t baseline{}, record{}, root{};
    uint64_t nonce{};
    std::shared_ptr<ProfileVersion> saved;
    bool recovering{}, committed{};
    Message issue;

    static std::string key() { return profile_name() + "-rename"; }
    static std::string journal() { return ProfileIO::profile_directory() + "/" + key() + ".conf"; }
    static std::string leaf(const std::string &path) { return path.substr(path.rfind('/') + 1); }
    static std::string extension(const std::string &name) {
        auto dot = name.rfind('.');
        return !dot || dot == name.npos ? "" : name.substr(dot);
    }
    static bool valid(const std::string &name) {
        return !name.empty() && name.size() <= NAME_MAX && name.front() != '.' && name.front() != ' ' &&
            name.back() != ' ' && name.back() != '.' && name.find_first_of("/\\") == name.npos &&
            std::none_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; });
    }

    int prepare(const std::set<int> &marks, const std::string &prefix, bool swap) {
        if (marks.empty() || (swap && marks.size() != 2) || (!swap && !valid(prefix))) return EINVAL;
        if (getentropy(&nonce, sizeof nonce) || !nonce) return EIO;
        std::set<std::string> seen;
        for (size_t i = 0; i < before.files.size(); ++i) {
            auto &file = before.files[i];
            bool selected = marks.count(i);
            if (selected || !file.version.inode || !file.parent.inode) {
                Snapshot parent, actual;
                if (!rename_parent(file.path, parent) || file.audit(actual) != Entry::Valid ||
                    !actual.version.filesystem || (selected && actual.info.st_nlink != 1)) {
                    issue = tr("Original cannot be verified") + ": " + file.path;
                    return EAGAIN;
                }
                file.version = actual.version;
                file.parent = parent.version;
                file.pinned = actual;
            }
            if (!selected) continue;
            if (!seen.insert(file.path).second) {
                issue = tr("Duplicate file — select only one: ") + file.path;
                return EINVAL;
            }
            auto name = prefix;
            auto suffix = extension(leaf(file.path));
            if (swap) {
                const auto &other = before.files[i == size_t(*marks.begin()) ? *marks.rbegin() : *marks.begin()];
                if (file.path == other.path || folder_of(file.path) != folder_of(other.path) ||
                    extension(leaf(other.path)) != suffix) return EINVAL;
                name = leaf(other.path);
            } else {
                if (marks.size() > 1) {
                    char number[24];
                    snprintf(number, sizeof number, "-%03zu", rows.size() + 1);
                    name += number;
                }
                name += suffix;
            }
            rows.push_back({i, name, {}, {}, {}});
        }
        return inspect();
    }

    int inspect() {
        issue.clear();
        after = before;
        std::map<std::string, Row *> sources, targets;
        std::set<std::string> stages;
        bool changed = false, blocked = false;
        for (auto &row : rows) {
            auto &file = before.files[row.slot];
            auto dir = file.path.substr(0, file.path.rfind('/') + 1);
            row.issue.clear();
            row.location.clear();
            row.stage = dir + "SzpontView-" + std::to_string(nonce) + "-" + std::to_string(row.slot) + extension(leaf(file.path));
            if (!valid(row.target) || extension(row.target) != extension(leaf(file.path)) ||
                dir.size() + row.target.size() > max_path || row.stage.size() > max_path ||
                leaf(row.stage).size() > NAME_MAX || !file.version.filesystem || !file.parent.filesystem ||
                !sources.emplace(file.path, &row).second || !stages.insert(row.stage).second) return EINVAL;
            auto target = dir + row.target;
            changed |= target != file.path;
            auto [it, unique] = targets.emplace(target, &row);
            if (!unique) row.issue = it->second->issue = tr("Duplicate name");
        }
        if (!changed) return EINVAL;
        for (auto &row : rows) {
            const auto &file = before.files[row.slot];
            Snapshot parent;
            auto target = file.path.substr(0, file.path.rfind('/') + 1) + row.target;
            if (!rename_parent(file.path, parent) || !same(parent.version, file.parent) ||
                sources.count(row.stage) || targets.count(row.stage)) row.issue = tr("Changed during review");
            for (const auto &path : std::set<std::string>{file.path, row.stage, target}) {
                file_version_t token{};
                if (szpont_lversion(path.c_str(), &token)) {
                    if (errno != ENOENT) row.issue = viewer_error(errno);
                    continue;
                }
                if (exact(token, file.version)) {
                    Entry probe = file;
                    probe.path = path;
                    if (path != file.path) probe.base.reset();
                    Snapshot actual;
                    if (!row.location.empty() || (!recovering && path != file.path) ||
                        probe.audit(actual) != Entry::Valid || actual.info.st_nlink != 1)
                        row.issue = tr("Changed during review");
                    else row.location = path;
                    continue;
                }
                // An occupied destination is allowed only for a participant
                // which will vacate it in the staging pass.
                auto participant = sources.find(path);
                if (participant != sources.end() && exact(token, before.files[participant->second->slot].version)) continue;
                auto done = targets.find(path);
                if (recovering && done != targets.end() && exact(token, before.files[done->second->slot].version)) continue;
                row.issue = tr("Name already exists");
            }
            if (row.location.empty()) row.issue = tr("Original cannot be verified");
            blocked |= bool(row.issue);
        }
        for (auto &file : after.files) {
            auto it = sources.find(file.path);
            if (it == sources.end()) continue;
            auto &row = *it->second;
            const auto &original = before.files[row.slot];
            if (!exact(file.version, original.version) || !same(file.parent, original.parent) ||
                (file.pinned.info.st_mode && !file.pinned.matches(original.pinned))) continue;
            file.path = file.path.substr(0, file.path.rfind('/') + 1) + row.target;
            file.base.reset();
            file.pinned = original.pinned;
        }
        std::string bytes;
        if (!after.encode(bytes)) return EFBIG;
        return blocked ? EEXIST : 0;
    }

    std::string encode() const {
        std::string data = "SVN1", session;
        if (!before.encode(session)) return {};
        auto put = [&](const auto &value) { data.append(reinterpret_cast<const char *>(&value), sizeof value); };
        auto text = [&](const std::string &s) { put(uint32_t(s.size())); data += s; };
        put(nonce); put(baseline); put(before.named.slot); text(before.named.name); text(session);
        put(uint32_t(rows.size()));
        for (auto &row : rows) { put(uint32_t(row.slot)); text(row.target); }
        put(checksum(data, data.size()));
        return data;
    }

    bool decode(int fd) {
        struct stat st{};
        if (!private_file(fd) || fversion(fd, &record) || !record.filesystem || fstat(fd, &st) ||
            st.st_size < 8 || st.st_size > off_t(max_session + max_files * (NAME_MAX + 8) + 256)) return false;
        std::string data(st.st_size, '\0');
        if (transfer(fd, data.data(), data.size()) || data.compare(0, 4, "SVN1")) return false;
        size_t pos = 4;
        auto get = [&](auto &value) {
            if (data.size() - pos < sizeof value) return false;
            memcpy(&value, data.data() + pos, sizeof value);
            pos += sizeof value;
            return true;
        };
        auto text = [&](std::string &s, size_t limit) {
            uint32_t size;
            if (!get(size) || size > limit || size > data.size() - pos) return false;
            s.assign(data, pos, size);
            pos += size;
            return true;
        };
        std::string session;
        uint32_t count, crc;
        auto &named = before.named;
        if (!get(nonce) || !nonce || !get(baseline) || !get(named.slot) || named.slot < temporary_selection ||
            named.slot >= library_slots || !text(named.name, name_limit) || (named.slot >= 0 && !valid_name(named.name)) ||
            !text(session, max_session) || !before.decode(session) || before.damaged_edits ||
            !get(count) || !count || count > before.files.size()) return false;
        named.version = baseline;
        rows.resize(count);
        for (auto &row : rows) {
            uint32_t index;
            if (!get(index) || index >= before.files.size() || !text(row.target, NAME_MAX)) return false;
            row.slot = index;
        }
        return get(crc) && pos == data.size() && crc == checksum(data, pos - 4);
    }

    int load() {
        ProfileIO::ProfileFile intent(key());
        auto state = intent.open_locked(false);
        if (state == ProfileRead::Loaded) state = intent.snapshot([&](int fd, const std::string &) { return decode(fd); });
        if (state == ProfileRead::Missing) return ENOENT;
        if (state != ProfileRead::Loaded) return EIO;
        recovering = true;
        return inspect();
    }

    bool attached() const {
        file_version_t now{}, dir{};
        return !szpont_lversion(ProfileIO::profile_directory().c_str(), &dir) && same(dir, root) &&
            !szpont_lversion(journal().c_str(), &now) && exact(now, record);
    }

    int move(Row &row, const std::string &dest) {
        const auto &file = before.files[row.slot];
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            Snapshot parent;
            if (!epoch || !attached() || !rename_parent(row.location, parent) || !same(parent.version, file.parent)) return EAGAIN;
            if (!szpont_publish_sibling(row.location.c_str(), dest.c_str(), &file.version, nullptr, &parent.version, epoch)) {
                row.location = dest;
                return sync_parent_directory(dest) ? 0 : EIO;
            }
            if (errno != EAGAIN) return errno;
        }
        return EAGAIN;
    }

    int run(bool release) {
        ProfileIO::ProfileFile intent(key());
        if (intent.open_locked(true) != ProfileRead::Loaded || szpont_lversion(ProfileIO::profile_directory().c_str(), &root)) return EIO;
        auto state = intent.snapshot([&](int fd, const std::string &) {
            file_version_t token{};
            return recovering && !fversion(fd, &token) && exact(token, record);
        });
        if (state != (recovering ? ProfileRead::Loaded : ProfileRead::Missing)) return EBUSY;
        if (int error = inspect(); error && (!release || error != EEXIST)) return error;
        if (release) {
            // A conflicting replacement is never accepted implicitly. Reopen
            // the verified subset through the usual per-occurrence review.
            std::map<std::string, std::string> located;
            for (auto &row : rows) if (!row.location.empty()) located[before.files[row.slot].path] = row.location;
            after = before;
            after.historical = true;
            after.named.slot = temporary_selection;
            for (size_t i = 0; i < after.files.size(); ++i) {
                auto path = after.files[i].path;
                auto it = located.find(path);
                if (it != located.end()) path = it->second;
                if (!after.probe(i, path)) after.missing.insert(i);
            }
            after.inspected = true;
        } else {
            const bool named = before.named.slot >= 0;
            ProfileTask save;
            save.operation = named ? Library::Update : Library::Legacy;
            save.action = ProfileTask::Action::Save;
            auto base = std::make_shared<ProfileVersion>();
            save.base = base;
            {
                ProfileIO::ProfileFile profile(named ? slot_name(before.named.slot) : profile_name());
                auto read = profile.open_locked(false);
                if (read == ProfileRead::Loaded) read = profile.snapshot([&](int fd, const std::string &) {
                    return !fversion(fd, &base->token) && load_bytes(fd, base->bytes, named);
                });
                if (read != ProfileRead::Loaded && read != ProfileRead::Missing) return EIO;
            }
            if (exact(baseline, base->token) && base->token.filesystem) {
                Session disk;
                std::string name, payload;
                if ((named && (!unwrap(base->bytes, name, payload) || name != before.named.name)) ||
                    !disk.decode(named ? payload : base->bytes)) return EINVAL;
            } else if (!exact(baseline, base->token)) {
                // The collection journal may have finished before a restart.
                Session disk;
                std::string name, payload, expected;
                if (!recovering || (named && (!unwrap(base->bytes, name, payload) || name != before.named.name)) ||
                    !disk.decode(named ? payload : base->bytes)) return EBUSY;
                after.lease = disk.lease;
                if (!after.encode(expected) || expected != (named ? payload : base->bytes)) return EBUSY;
                for (auto &row : rows) if (row.location != after.files[row.slot].path) return EBUSY;
                saved = base;
            }
            if (!recovering) {
                auto data = encode();
                std::string diagnostic;
                if (data.empty() || intent.publish([&](FILE *out) {
                    return fwrite(data.data(), 1, data.size(), out) == data.size();
                }, {}, diagnostic, [&](int fd, const std::string &) {
                    SourceRename check;
                    if (!check.decode(fd)) return false;
                    record = check.record;
                    return true;
                }) != ProfileSave::Saved) return EIO;
                recovering = true;
            }
            for (auto &row : rows) {
                if (row.location == after.files[row.slot].path || row.location == row.stage) continue;
                if (int error = move(row, row.stage)) return error;
            }
            for (auto &row : rows) {
                auto &target = after.files[row.slot];
                if (row.location != target.path) {
                    if (int error = move(row, target.path)) return error;
                }
                Snapshot actual;
                if (!sync_parent_directory(target.path) || target.audit(actual) != Entry::Valid) return EAGAIN;
                target.pinned = actual;
            }
            if (!saved) {
                save.repair = true;
                save.session = std::make_shared<Session>(after);
                for (size_t i = 0; i < before.files.size(); ++i)
                    if (before.files[i].path == after.files[i].path) save.session->skipped.insert(i);
                if (int error = save.execute()) return error;
                saved = save.candidate;
            }
            committed = true;
        }
        auto epoch = szpont_tree_epoch();
        file_version_t dir{};
        if (!attached() || szpont_lversion(ProfileIO::profile_directory().c_str(), &dir) || !same(dir, root) ||
            szpont_publish_sibling(journal().c_str(), nullptr, &record, nullptr, &dir, epoch) ||
            !sync_parent_directory(journal())) return EIO;
        return 0;
    }
};

struct ImageViewerWindow::RenameWindow final : ViewerWindow {
    ImageViewerWindow &viewer;
    std::shared_ptr<SourceRename> plan;
    std::shared_ptr<ViewList> list = std::make_shared<ViewList>();
    std::shared_ptr<ViewLabel> hint = std::make_shared<ViewLabel>();
    std::shared_ptr<TextBox> stem = std::make_shared<TextBox>();
    uint64_t ticket, revision, edits, profile;
    bool confirming{};

    RenameWindow(ImageViewerWindow &owner, std::shared_ptr<SourceRename> job, int error = 0)
        : ViewerWindow(740, 486, tr("Rename originals")), viewer(owner), plan(std::move(job)),
          ticket(owner.worker_ticket()), revision(owner.worker_revision()), edits(owner.edit_generation_),
          profile(owner.profile_generation_) {
        set_app_id("szpontview");
        auto button = [&](Message text, int x, int w, auto fn) {
            auto b = std::make_shared<ViewButton>(text);
            b->on_click.connect(fn);
            place_control(b, x, 440, w, 34);
        };
        place_control(list, 12, 48, 716, 312);
        place_control(hint, 12, 365, 716, 32);
        button(tr("Cancel"), 604, 124, [this] { close(); });
        std::vector<ViewEntry> entries;
        if (plan->rows.empty()) {
            place_control(std::make_shared<ViewLabel>(tr("Ctrl/Shift: select originals. Enter a stem; series add -001, -002…")), 12, 8, 716, 32);
            place_control(stem, 12, 400, 716, 32);
            list->set_multiple(true);
            for (auto &file : plan->before.files) entries.push_back({SourceRename::leaf(file.path), file.path, {}});
            list->set_entries(std::move(entries));
            list->set_selected(plan->before.active);
            auto name = SourceRename::leaf(plan->before.files[plan->before.active].path);
            stem->set_text(name.substr(0, name.size() - SourceRename::extension(name).size()));
            button(tr("Preview"), 12, 166, [this] { preview(false); });
            button(tr("Swap two names"), 186, 220, [this] { preview(true); });
            set_focused_widget(stem.get());
            return;
        }
        auto destination = plan->before.named.slot >= 0 ? Message(plan->before.named.name) : tr("Resume list");
        place_control(std::make_shared<ViewLabel>(tr("Rename originals and save view and edits to: ") + destination), 12, 8, 716, 32);
        size_t done = 0;
        for (auto &row : plan->rows) {
            auto &from = plan->before.files[row.slot].path;
            Message title = SourceRename::leaf(from) + " → " + row.target;
            if (row.issue) title = row.issue + " · " + title;
            else if (row.location == plan->after.files[row.slot].path) { title = "✓ " + title; ++done; }
            entries.push_back({title, row.location.empty() ? from : row.location, {}});
        }
        list->set_entries(std::move(entries));
        list->set_selected(0);
        hint->set_text(error ? tr("Review the marked rows before continuing.") :
            Message(std::to_string(done) + " / " + std::to_string(plan->rows.size())));
        if (!error) button(plan->recovering ? tr("Resume") : tr("Rename"), 12, 142, [this] { apply(false); });
        button(plan->recovering ? tr("Refresh") : tr("Back"), 162, 124, [this] {
            if (!ready()) return;
            close();
            viewer.review_rename();
        });
        if (plan->recovering) button(tr("Keep current names"), 294, 278, [this] {
            if (confirming) return apply(true);
            confirming = true;
            hint->set_text(tr("Click again to forget the plan. Staging names will remain on disk."));
        });
        set_focused_widget(list.get());
    }

    void on_key_down(KeyEvent &event) override { if (event.keysym() == XK_Escape) close(); }

    bool ready() {
        if (!is_visible() || viewer.profile_busy_ || viewer.closing_) return false;
        if (!viewer.session_current(ticket) || viewer.worker_revision() != revision || viewer.pending_profile_ ||
            viewer.pending_sync_ || viewer.exporting_ || viewer.loading_ || viewer.transforming() ||
            viewer.edit_generation_ != edits || viewer.profile_generation_ != profile) {
            hint->set_text(tr("View changed; review paths again"));
            return false;
        }
        return true;
    }

    void preview(bool swap) {
        if (!ready()) return;
        auto next = std::make_shared<SourceRename>(*plan);
        auto self = std::static_pointer_cast<RenameWindow>(viewer.library_window_);
        viewer.dispatch([next, marks = list->selected_indices(), prefix = stem->text(), swap] {
            return next->prepare(marks, prefix, swap);
        }, [self, next](int error) {
            auto &owner = self->viewer;
            owner.profile_busy_ = false;
            owner.update();
            if (!self->ready()) return;
            if (error && error != EEXIST) return self->hint->set_text(next->issue ? next->issue :
                error == EINVAL ? tr("Check the stem. Swap requires two different names in one folder with the same extension.") : viewer_error(error));
            self->close();
            owner.library_window_ = std::make_shared<RenameWindow>(owner, next, error);
            owner.library_window_->show();
        });
        viewer.profile_busy_ = true;
        hint->set_text(tr("Checking selected originals…"));
    }

    void apply(bool release) {
        if (!ready()) return;
        auto job = plan;
        auto &owner = viewer;
        owner.dispatch([job, release] { return job->run(release); },
            [&owner, job, release, fresh = !job->recovering, ticket = ticket, edits = edits](int error) {
                owner.relocating_ = owner.profile_busy_ = false;
                owner.update();
                if (job->committed) {
                    ++owner.profile_generation_;
                    if (job->before.named.slot < 0) owner.profile_base_ = job->saved;
                    else if (owner.opened_list_.slot == job->before.named.slot &&
                             exact(owner.opened_list_.version, job->baseline)) owner.opened_list_.version = job->saved->token;
                }
                if (owner.closing_ || !owner.session_current(ticket) || owner.edit_generation_ != edits) return;
                if (job->committed) {
                    owner.follow_rename(job->before, job->after);
                    if (fresh && owner.current_) owner.collection_saved();
                }
                if (error) {
                    owner.fail(tr("Rename originals"), tr("Rename interrupted · F2 to review") + " · " + viewer_error(error));
                    if (job->recovering && !job->committed && !owner.refresh_blocked(true)) owner.review_rename();
                    else if (error == EEXIST && !job->recovering && !owner.refresh_blocked(true)) {
                        owner.library_window_ = std::make_shared<RenameWindow>(owner, job, error);
                        owner.library_window_->show();
                    }
                    return;
                }
                if (release) {
                    if (owner.current_) owner.follow_rename(job->before, job->after);
                    else {
                        auto session = std::make_shared<Session>(std::move(job->after));
                        session->ticket = ticket;
                        session->edit_generation = edits;
                        session->profile_generation = owner.profile_generation_;
                        owner.review_collection(session);
                    }
                } else if (!owner.current_) {
                    if (job->before.named.slot < 0) owner.resume_collection();
                    else {
                        auto named = job->before.named;
                        named.version = job->saved->token;
                        owner.save_collection(false, Library::Open, named);
                    }
                } else owner.notice_ = tr("Renamed originals: ") + std::to_string(job->rows.size());
            });
        owner.relocating_ = owner.profile_busy_ = true;
        close();
        owner.update();
    }
};

void ImageViewerWindow::review_rename(bool startup, RecoveryWindow separate) try {
    auto job = std::make_shared<SourceRename>();
    dispatch([job] { return job->load(); },
        [this, job, startup, separate = std::move(separate), ticket = worker_ticket()](int error) {
            profile_busy_ = false;
            update();
            if (closing_) return;
            if (startup && (error == ENOENT || separate || !session_current(ticket) || refresh_blocked())) {
                if (error != ENOENT) profile_error_ = tr("Rename interrupted · F2 to review");
                return review_recovery(true, 0, separate);
            }
            if (!session_current(ticket) || refresh_blocked(true)) return;
            if (error == ENOENT) {
                if (!capture_rename(job->before)) return (void)fail(tr("Rename originals"), tr("Open a disk image first"));
                job->baseline = job->before.named.slot >= 0 ? job->before.named.version : profile_base_->token;
                error = 0;
            } else if (error && error != EEXIST) {
                fail(tr("Rename originals"), viewer_error(error));
                if (startup) review_recovery(true);
                return;
            }
            library_window_ = std::make_shared<RenameWindow>(*this, job, error);
            library_window_->show();
        });
    profile_busy_ = true;
    update();
} catch (const std::bad_alloc &) { fail(tr("Rename originals"), viewer_error(ENOMEM)); }
