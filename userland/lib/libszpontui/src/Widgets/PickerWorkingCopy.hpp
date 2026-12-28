#pragma once

// Keep the account lock through publication. The first marker owns an empty
// inode, not publishable bytes; only the second, fsynced revision may be used.
struct PickerWorkingCopy : PickerExportRecovery {
    explicit PickerWorkingCopy(const PickerViewProfile &p) : PickerExportRecovery(p, true) {}

    static int source_fd(const CollectedDocument &doc, int fd) {
        DocumentVersion now;
        file_version_t held{};
        if (int rc = now.parent.read(parent_dir(doc.path), -1, false)) return rc;
        if (int rc = now.file.read(doc.path, -1, false)) return rc;
        if (fversion(fd, &held)) return errno;
        return doc.approved.same_parent(now) && doc.approved.file.same_revision(now.file) &&
               picker_revision(held, now.file.object) && S_ISREG(now.file.type) &&
               now.file.size == doc.approved.file.size && now.file.size >= 0 ? 0 : EAGAIN;
    }

    static int inspect(Plan &p, const CollectedDocument &doc, const PickerViewProfile &profile) {
        if (!CollectionRelocation::safe(p.target) || p.target == "/" ||
            !doc.approved.file.object.filesystem || !doc.approved.parent.object.filesystem ||
            !p.parent.filesystem) return EINVAL;
        auto folder = parent_dir(p.target);
        if (int rc = CollectionRelocation::directories(folder)) return rc;
        if (PickerIdentity::same(p.parent, profile.pinned)) return EPERM;
        PickerDestination dest;
        dest.requirements = {uint64_t(doc.approved.file.size)};
        // Two small markers coexist while the streaming record is replaced.
        if (p.parent.filesystem == profile.pinned.filesystem) {
            dest.requirements.workspace_files = 2;
            dest.requirements.workspace_bytes = 8192;
        }
        int rc = dest.inspect(p.target, {}, {});
        p.capacity = dest;
        if (dest.existing || rc == EISDIR) return EEXIST;
        if (rc) return rc;
        if (!PickerIdentity::same(p.parent, dest.identity.object)) return EAGAIN;
        p.parent = dest.identity.object;
        return 0;
    }

    template<class Cancelled>
    static int transfer(int input, int output, off_t remaining, Cancelled cancelled) {
        std::vector<char> buffer(65536);
        while (remaining > 0) {
            if (cancelled()) return ECANCELED;
            auto n = read(input, buffer.data(), std::min<size_t>(remaining, buffer.size()));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return n ? errno : EAGAIN;
            for (ssize_t at = 0; at < n;) {
                if (cancelled()) return ECANCELED;
                auto written = write(output, buffer.data() + at, n - at);
                if (written < 0 && errno == EINTR) continue;
                if (written <= 0) return written ? errno : EIO;
                at += written;
            }
            remaining -= n;
        }
        return Plan::sync(output);
    }

    template<class Cancelled>
    static int verify_bytes(int input, int output, off_t length, Cancelled cancelled) {
        struct stat st{};
        if (fstat(output, &st)) return errno;
        if (st.st_size != length || st.st_nlink != 1) return EAGAIN;
        std::vector<char> a(65536), b(a.size());
        for (off_t offset = 0; offset < length;) {
            size_t count = std::min<size_t>(a.size(), length - offset);
            auto fill = [&](int fd, char *data) {
                for (size_t at = 0; at < count;) {
                    if (cancelled()) return ECANCELED;
                    auto n = pread(fd, data + at, count - at, offset + at);
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) return n ? errno : EAGAIN;
                    at += n;
                }
                return 0;
            };
            if (int rc = fill(input, a.data())) return rc;
            if (int rc = fill(output, b.data())) return rc;
            if (memcmp(a.data(), b.data(), count)) return EAGAIN;
            offset += count;
        }
        return 0;
    }

    template<class Cancelled>
    int run(Plan &p, Documents &docs, Cancelled cancelled, std::shared_ptr<BitmapSurface> &image, Size box) {
        auto request = p.request;
        if (request == Plan::Preview && (p.phase != Plan::Planned || p.ticket.filesystem)) return EAGAIN;
        if (request != Plan::Preview || pending()) {
            Plan saved;
            Documents original;
            auto state = load(saved, original);
            if (state == ProfileRead::Loaded) {
                bool reviewed = picker_revision(saved.ticket, p.ticket);
                if (streaming) {
                    // Never authorize a partial file for publication. Offer
                    // removal only for the same inode and reviewed revision.
                    file_version_t now{};
                    if (!szpont_lversion(saved.temporary.c_str(), &now) && PickerIdentity::same(now, saved.staged))
                        saved.staged = now;
                }
                saved.conflict = streaming || !reconcile(saved);
                if (reviewed && request == Plan::Discard) {
                    if (saved.phase == Plan::Prepared && !matches(saved.temporary, {})) {
                        if (!picker_revision(p.staged, saved.staged)) return EAGAIN;
                        if (int rc = remove_stage(saved)) return rc;
                    }
                    return retire();
                }
                p = std::move(saved);
                docs = std::move(original);
                if (!reviewed || request == Plan::Review || p.conflict) {
                    p.request = Plan::Review;
                    return 0;
                }
                p.request = request;
                if (p.phase == Plan::Installed) {
                    p.published = true;
                    return finish(p);
                }
            } else if (state != ProfileRead::Missing) return errno == ENOSPC ? ENOSPC : EACCES;
            else if (p.ticket.filesystem || p.phase != Plan::Planned || request != Plan::Publish) return EAGAIN;
        }
        if (docs.size() != 1 || !profile.attached()) return EACCES;
        const auto &doc = docs.front();
        if (!CollectionRelocation::safe(doc.path) || doc.approved.file.link.inode || doc.approved.parent.link.inode)
            return EINVAL;
        if (int rc = CollectionRelocation::directories(parent_dir(doc.path))) return rc;
        Plan::Stage input, stage;
        input.fd = ::open(doc.path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
        if (input.fd < 0) return errno;
        if (int rc = source_fd(doc, input.fd)) return rc;
        if (cancelled()) return ECANCELED;
        auto folder = parent_dir(p.target);
        if (p.phase == Plan::Planned) {
            if (int rc = inspect(p, doc, profile)) return rc;
            if (request == Plan::Preview) {
                image = picker_thumbnail(input.fd, doc.approved.file.size, "", 0, box, cancelled);
                return source_fd(doc, input.fd);
            }
        }
        stage.dir = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        file_version_t held{};
        if (stage.dir < 0 || fversion(stage.dir, &held)) return errno;
        if (!PickerIdentity::same(held, p.parent)) return EAGAIN;
        if (p.phase == Plan::Planned) {
            stage.name = join_path(folder, stage_prefix(p) + "XXXXXX");
            if (stage.name.size() > 255) return ENAMETOOLONG;
            stage.fd = mkstemp(stage.name.data());
            if (stage.fd < 0) return errno;
            if (fcntl(stage.fd, F_SETFD, FD_CLOEXEC) < 0 || fversion(stage.fd, &p.staged)) return errno;
            p.temporary = stage.name;
            p.phase = Plan::Prepared;
            p.records = {doc.path};
            p.count = 1;
            streaming = true;
            if (int rc = Plan::sync(stage.dir)) return rc;
            if (!reconcile_stage(p)) return EAGAIN;
            if (!store(p, docs)) return errno == ENOSPC ? ENOSPC : EIO;
            stage.name.clear(); // the durable marker now owns cleanup
            int rc = transfer(input.fd, stage.fd, doc.approved.file.size, cancelled);
            if (fversion(stage.fd, &p.staged)) return errno;
            // A writer could have changed an earlier block before fversion.
            // Verify the captured revision before making it recoverable.
            if (!rc) rc = verify_bytes(input.fd, stage.fd, doc.approved.file.size, cancelled);
            if (!rc) rc = source_fd(doc, input.fd);
            if (!rc && cancelled()) rc = ECANCELED;
            streaming = false;
            if (!rc && !store(p, docs)) rc = errno == ENOSPC ? ENOSPC : EIO;
            if (rc) {
                if (!remove_stage(p)) retire();
                return rc;
            }
        }
        // Journal updates and creation of the sibling advance the tree epoch.
        // Check both names and the open descriptor within the final epoch.
        auto epoch = szpont_tree_epoch();
        if (int rc = source_fd(doc, input.fd)) return rc;
        if (!reconcile_stage(p) || !profile.attached() || !matches(marker, intent)) return EAGAIN;
        if (fversion(stage.dir, &held)) return errno;
        if (!PickerIdentity::same(held, p.parent)) return EAGAIN;
        if (cancelled()) return ECANCELED;
        if (szpont_publish_sibling(p.temporary.c_str(), p.target.c_str(), &p.staged, nullptr, &held, epoch)) return errno;
        p.phase = Plan::Installed;
        p.published = true;
        return finish(p);
    }

    static bool reconcile_stage(const Plan &p) {
        auto folder = parent_dir(p.target);
        file_version_t current{};
        return !CollectionRelocation::directories(folder) && !szpont_lversion(folder.c_str(), &current) &&
               PickerIdentity::same(current, p.parent) && matches(p.temporary, p.staged) && matches(p.target, {});
    }
};

struct WorkingCopyPanel : Widget {
    using Plan = PickerExportPlan;
    CollectedDocument source;
    Plan plan;
    std::string folder, message;
    bool ready{}, recovery{}, confirming{};
    std::shared_ptr<std::atomic<bool>> cancel;
    std::shared_ptr<BitmapSurface> image;
    std::shared_ptr<TextBox> name{std::make_shared<TextBox>()};
    std::shared_ptr<Button> browse{std::make_shared<Button>(picker_text("Use folder"))};
    std::shared_ptr<Button> back{std::make_shared<Button>(picker_text("Back"))};
    std::shared_ptr<Button> check{std::make_shared<Button>(picker_text("Preview"))};
    std::shared_ptr<Button> open_copy{std::make_shared<Button>(picker_text("Copy and open"))};
    std::shared_ptr<Button> discard{std::make_shared<Button>(picker_text("Discard"))};

    WorkingCopyPanel() : Widget("WorkingCopyPanel") {
        add_child(name);
        for (auto &b : {browse, back, check, open_copy, discard}) add_child(b);
        name->on_text_changed.connect([this](const std::string &) { invalidate_preview(); });
        set_visible(false);
    }

    void invalidate_preview() {
        ready = false;
        message = picker_text("Preview to check document versions and the destination.");
        controls();
    }

    void controls() {
        name->set_enabled(!cancel && !recovery);
        browse->set_enabled(name->is_enabled());
        back->set_text(picker_text(cancel ? "Cancel" : "Back"));
        check->set_enabled(!cancel);
        check->set_text(picker_text(recovery ? "Review again" : "Preview"));
        discard->set_visible(recovery && plan.ticket.filesystem);
        discard->set_enabled(!cancel);
        discard->set_text(picker_text(confirming ? "Confirm delete" : "Discard"));
        open_copy->set_enabled(ready && !cancel && !confirming);
        open_copy->set_text(picker_text(plan.phase == Plan::Installed ? "Open" : "Copy and open"));
        update();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int gap = ui_px(12), h = ThemeManager::instance().control_height();
        int w = (width() - 5 * gap) / 4;
        browse->set_bounds({width() - gap - w, ui_px(106), w, h});
        name->set_bounds({ui_px(98), browse->bounds().bottom() + gap, width() - ui_px(98) - gap, h});
        int x = gap;
        for (auto &b : {discard, back, check, open_copy}) {
            b->set_bounds({x, height() - gap - h, w, h});
            x += gap + w;
        }
    }

    void on_paint(Painter &p) override {
        auto &t = current_theme();
        int x = ui_px(12), w = width() - 2 * x;
        p.fill_rect({0, 0, width(), height()}, t.surface());
        p.draw_text({x, 0, w, ui_px(44)}, picker_text(recovery ? "Recover copy…" : "Working copy…"), t.title_font(), t.text_primary());
        draw_message(p, {x, ui_px(44), w, ui_px(58)}, PickerCollectionExport::display(source.path), t.default_font(), t.text_secondary(), 2);
        draw_message(p, {x, browse->bounds().y, browse->bounds().x - 2*x, browse->height()},
                     PickerCollectionExport::display(folder), t.default_font(), t.text_primary(), 2);
        p.draw_text({x, name->bounds().y, ui_px(82), name->height()}, picker_text("Name"), t.default_font(), t.text_primary());
        int top = name->bounds().bottom() + x;
        if (image && top + image->height() < back->bounds().y - ui_px(96))
            p.draw_bitmap({(width() - image->width()) / 2, top}, *image);
        if (recovery && !plan.temporary.empty())
            draw_message(p, {x, top, w, ui_px(60)}, PickerCollectionExport::display(plan.temporary), t.caption_font(), t.text_secondary(), 2);
        draw_message(p, {x, back->bounds().y - ui_px(96), w, ui_px(90)}, message, t.default_font(), t.text_primary(), 4);
    }
};
