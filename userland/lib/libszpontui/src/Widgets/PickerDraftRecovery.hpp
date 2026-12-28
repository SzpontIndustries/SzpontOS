#pragma once

// Included in the picker's private namespace. A lock follows the published
// inode, not the PID: a crash releases it and PID reuse cannot hide a draft.
struct PickerDraft {
    struct Lease {
        std::string path;
        file_version_t version{};
        int fd{-1};
        ~Lease() { if (fd >= 0) close(fd); }
    };
    std::shared_ptr<Lease> lease;
    PickerCollections::Documents documents;
    std::string filter, folder;
    uint64_t focus{};
    std::vector<uint64_t> pending;
    std::vector<std::string> notes;
    bool scan{};
    std::string after;
    int error{};

    bool process(PickerCollections::Codec &c, const std::string &scope) {
        constexpr uint64_t magic = 0x3154464152445053ULL;
        constexpr uint64_t with_hits = 0x3254464152445053ULL;
        uint64_t tag = with_hits, uid = geteuid(), count = documents.size();
        std::string key = scope;
        if (!c.number(tag) || (tag != magic && tag != with_hits) || !c.number(uid) || uid != geteuid() ||
            !c.text(key, 8192) || key != scope || !c.text(filter, 4096) ||
            !c.text(folder, 255) || folder.front() != '/' || !c.number(focus) ||
            !c.number(count) || !count || count > FilePicker::collection_limit || focus >= count) return false;
        documents.resize(count);
        pending.resize(count);
        std::set<std::string> seen;
        for (size_t i = 0; i < count; ++i) {
            auto &doc = documents[i];
            if (!c.text(doc.path, 255, true) || doc.path.front() != '/' || doc.path.back() == '/' ||
                !seen.insert(doc.path).second || !c.identity(doc.approved.file, S_IFREG) ||
                !c.identity(doc.approved.parent, S_IFDIR) || (tag == with_hits && !c.positions(doc)) ||
                !c.number(pending[i]) || pending[i] > 1) return false;
        }
        return c.reading ? c.pos == c.bytes.size() : c.bytes.size() <= PickerCollections::max_bytes;
    }
};

struct PickerDraftStore {
    using Lease = PickerDraft::Lease;
    std::string scope, prefix;
    std::shared_ptr<Lease> current;
    bool removal_pending{};

    PickerDraftStore(const std::string &app, const std::string &purpose) {
        scope = std::to_string(app.size()) + ":" + app + ":multi-open:" + purpose;
        uint64_t hash = 14695981039346656037ULL;
        for (unsigned char c : scope) hash = (hash ^ c) * 1099511628211ULL;
        prefix = ".fp-draft-" + std::to_string(geteuid()) + "-" + std::to_string(hash) + "-";
    }

    static bool private_file(int fd, struct stat &st) {
        return !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
               !(st.st_mode & 077) && st.st_nlink == 1;
    }

    int discover(const PickerViewProfile &profile, PickerDraft &out) {
        std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(profile.directory.c_str()), closedir);
        if (!dir) return errno;
        std::vector<std::string> names;
        while (auto *entry = readdir(dir.get())) {
            std::string name = entry->d_name;
            if (name.size() == prefix.size() + 16 && !name.compare(0, prefix.size(), prefix) &&
                name.find_first_not_of("0123456789abcdef", prefix.size()) == std::string::npos)
                names.push_back(profile.directory + "/" + name);
        }
        std::sort(names.begin(), names.end());
        std::rotate(names.begin(), std::upper_bound(names.begin(), names.end(), out.after), names.end());
        for (auto &path : names) {
            auto lease = std::make_shared<Lease>();
            lease->path = path;
            int fd = lease->fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
            struct stat st{};
            if (fd < 0 || !private_file(fd, st) || flock(fd, LOCK_EX | LOCK_NB) ||
                st.st_size <= 0 || size_t(st.st_size) > PickerCollections::max_bytes ||
                fversion(fd, &lease->version) || !lease->version.filesystem) continue;
            PickerCollections::Codec codec;
            codec.reading = true;
            codec.bytes.resize(st.st_size);
            size_t pos = 0;
            while (pos < codec.bytes.size()) {
                auto n = read(fd, codec.bytes.data() + pos, codec.bytes.size() - pos);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                pos += n;
            }
            PickerDraft candidate;
            if (pos != codec.bytes.size() || !candidate.process(codec, scope) || !profile.attached() ||
                !PickerJournal::matches(path, lease->version)) continue;
            candidate.lease = std::move(lease);
            candidate.scan = true;
            out = std::move(candidate);
            break;
        }
        return 0;
    }

    static int publish(const PickerViewProfile &profile, const Lease &source, const Lease *target) {
        for (int i = 0; i < 4; ++i) {
            auto tree = szpont_tree_epoch();
            file_version_t parent{};
            if (!profile.attached() || szpont_lversion(profile.directory.c_str(), &parent) ||
                !PickerIdentity::same(parent, profile.pinned)) return EACCES;
            if (!szpont_publish_sibling(source.path.c_str(), target ? target->path.c_str() : nullptr,
                    &source.version, target && target->version.filesystem ? &target->version : nullptr,
                    &parent, tree)) return 0;
            if (errno != EAGAIN) return errno;
        }
        return EAGAIN;
    }

    int execute(const PickerViewProfile &profile, PickerDraft &draft) {
        if (draft.lease) current = std::move(draft.lease);
        if (!draft.scan && draft.documents.empty() && !current && !removal_pending) return 0;
        if (!profile.attached()) return EACCES;
        if (!ProfileIO::make_directory(profile.directory)) return errno == ENOSPC ? ENOSPC : EACCES;
        if (!profile.attached()) return EACCES;
        if (draft.scan) return discover(profile, draft);
        PickerCollectionJournal::Stage dir{open(profile.directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
        file_version_t parent{};
        if (dir.fd < 0 || fversion(dir.fd, &parent) || !PickerIdentity::same(parent, profile.pinned)) return EACCES;
        if (draft.documents.empty()) {
            if (current) {
                if (int error = publish(profile, *current, nullptr)) return error;
            }
            current.reset();
            removal_pending = fsync(dir.fd) != 0;
            return removal_pending ? errno : 0;
        }
        PickerCollections::Codec codec;
        if (!draft.process(codec, scope)) return EINVAL;
        unsigned long nonce[2];
        if (getentropy(nonce, sizeof(nonce))) return errno;
        auto hex = [](unsigned long n) {
            char text[17];
            snprintf(text, sizeof(text), "%016lx", n);
            return std::string(text);
        };
        Lease target;
        target.path = current ? current->path : profile.directory + "/" + prefix + hex(nonce[0]);
        if (current) target.version = current->version;
        auto stage = std::make_shared<Lease>();
        stage->path = profile.directory + "/.fp-writing-" + hex(nonce[1]);
        int fd = stage->fd = open(stage->path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return errno;
        struct stat st{};
        int error = 0;
        if (!private_file(fd, st) || flock(fd, LOCK_EX | LOCK_NB)) error = EACCES;
        for (size_t pos = 0; !error && pos < codec.bytes.size();) {
            auto n = write(fd, codec.bytes.data() + pos, codec.bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) error = n ? errno : EIO;
            else pos += n;
        }
        if (!error && fsync(fd)) error = errno;
        if (fversion(fd, &stage->version) || !stage->version.filesystem) return EIO;
        // Hold both locks over the CAS; discovery never sees a live snapshot
        // without a lock, including the first publication after recovery.
        if (!error) error = publish(profile, *stage, &target);
        if (error) {
            publish(profile, *stage, nullptr);
            return error;
        }
        stage->path.swap(target.path);
        current = std::move(stage);
        removal_pending = false;
        return fsync(dir.fd) ? errno : 0;
    }
};

struct PickerDraftReview : Widget {
    std::unique_ptr<PickerDraft> offer;
    std::vector<bool> included;
    bool confirming{};
    std::shared_ptr<ListBox> list{std::make_shared<ListBox>()};
    std::shared_ptr<Button> toggle{std::make_shared<Button>(picker_text("Include / skip"))};
    std::shared_ptr<Button> later{std::make_shared<Button>(picker_text("Later"))};
    std::shared_ptr<Button> next{std::make_shared<Button>(picker_text("Next draft"))};
    std::shared_ptr<Button> discard{std::make_shared<Button>(picker_text("Discard"))};
    std::shared_ptr<Button> recover{std::make_shared<Button>()};

    PickerDraftReview() : Widget("PickerDraftReview") {
        add_child(list);
        for (auto &button : {later, next, discard, toggle, recover}) add_child(button);
        toggle->on_click.connect([this] { flip(list->selected()); });
        list->on_activated.connect([this](int index) { flip(index); });
        set_visible(false);
    }

    void flip(int index) {
        if (index < 0) return;
        included[index] = !included[index];
        refresh(index);
    }

    void refresh(int index) {
        confirming = false;
        discard->set_text(picker_text("Discard"));
        std::vector<ListEntry> rows;
        size_t count = 0;
        for (size_t i = 0; i < included.size(); ++i) {
            if (included[i]) ++count;
            rows.push_back({std::string(included[i] ? "[+] " : "[ ] ") + offer->documents[i].path,
                            offer->notes[i], ":file"});
        }
        list->set_entries(std::move(rows), true);
        list->set_selected(index);
        recover->set_text(picker_text("Recover ") + std::to_string(count));
        recover->set_enabled(count != 0);
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int gap = ui_px(10), h = ThemeManager::instance().control_height();
        int y = height() - gap - h, w = (width() - 6 * gap) / 5, x = gap;
        for (auto &button : {later, next, discard, toggle, recover}) {
            button->set_bounds({x, y, w, h});
            x += gap + w;
        }
        list->set_bounds({gap, ui_px(108), width() - gap * 2, y - gap - ui_px(108)});
    }

    void on_paint(Painter &p) override {
        if (!offer) return;
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        Rect line{ui_px(12), ui_px(6), width() - ui_px(24), ui_px(28)};
        p.draw_text(line, picker_text("Interrupted selection"), theme.title_font(), theme.text_primary());
        line.y += line.height;
        p.draw_text(line, offer->folder, theme.default_font(), theme.text_secondary());
        line.y += line.height;
        line.height = ui_px(40);
        draw_message(p, line, picker_text("Recover replaces this draft with the included files. Repair moved files with Relocate."),
                     theme.caption_font(), theme.text_primary(), 2);
    }
};
