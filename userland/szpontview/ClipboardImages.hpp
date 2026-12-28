// Included after Worker, inside SzpontView. The immutable leaf is the image
// ID: SVW sessions, SVD drafts and historical versions already store its
// absolute path and both file and directory identities.
namespace {
std::string clipboard_root() {
    auto root = ProfileIO::profile_directory();
    if (root.empty() || root.front() != '/') return {};
    return root + "/szpontview-" + std::to_string(getuid()) + "-clipboard";
}

bool clipboard_leaf(std::string_view name) {
    return name.size() == 36 && name.substr(32) == ".png" &&
           name.find_first_not_of("0123456789abcdef") == 32;
}

struct ClipboardStore {
    std::string root = clipboard_root();
    int fd{-1};
    ~ClipboardStore() { if (fd >= 0) close(fd); }

    int begin(bool create) {
        if (root.empty()) return EACCES;
        if (create && !ProfileIO::make_directory(root)) return errno ? errno : EACCES;
        fd = open(root.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return errno;
        struct stat st{};
        if (fstat(fd, &st) || st.st_uid != getuid() || (st.st_mode & 0077)) return EACCES;
        if (create && !sync_parent_directory(root)) return errno ? errno : EIO;
        return 0;
    }

    int put(const std::string &bytes, std::string &path) {
        unsigned char nonce[16];
        if (getentropy(nonce, sizeof nonce)) return errno;
        std::string name;
        for (auto byte : nonce) {
            constexpr char hex[] = "0123456789abcdef";
            name += hex[byte >> 4];
            name += hex[byte & 15];
        }
        name += ".png";
        path = root + '/' + name;
        int out = openat(fd, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (out < 0) return errno;
        int error = 0;
        for (size_t pos = 0; pos < bytes.size();) {
            ssize_t n = write(out, bytes.data() + pos, std::min<size_t>(65536, bytes.size() - pos));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { error = n ? errno : EIO; break; }
            pos += n;
        }
        if (!error && fsync(out)) error = errno;
        if (close(out) && !error) error = errno;
        if (!error && fsync(fd)) error = errno;
        if (error) {
            unlinkat(fd, name.c_str(), 0);
            fsync(fd);
        }
        return error;
    }
};
} // namespace

bool ImageViewerWindow::Entry::clipboard_image() const {
    auto slash = path.rfind('/');
    return slash != path.npos && slash && clipboard_leaf(std::string_view(path).substr(slash + 1)) &&
           path.substr(0, slash) == clipboard_root();
}

std::shared_ptr<ImageViewerWindow::MergeLayout> ImageViewerWindow::capture_layout() const {
    auto layout = std::make_shared<MergeLayout>();
    if (current_) {
        layout->files = current_->collection;
        layout->active = current_->position;
        layout->cursor = collection_cursor_;
        layout->pending = draft_.pending;
        layout->exported = draft_.exported;
        layout->problems = problems_;
        layout->dirty = collection_dirty_;
    }
    return layout;
}

void ImageViewerWindow::append_png(unsigned long owner, std::string bytes) try {
    stop_slides();
    if (refresh_blocked() || !worker_available() || pending_sync_ || pending_profile_ || profile_busy_)
        return (void)fail(tr("Clipboard"), tr("Collection busy; finish the current operation first"));
    if (draft_.deferred) return (void)fail(tr("Clipboard"), tr("Resolve deferred recovery edits first"));
    if (current_ && current_->detached()) return (void)fail(tr("Clipboard"), tr("Open a collection first"));
    auto layout = capture_layout();
    auto original = layout->files;
    auto files = original ? std::make_shared<Files>(*original) : std::make_shared<Files>();
    if (current_ && !original) {
        layout->active = layout->cursor = 0;
        files->push_back({{current_file_, displayed_.token(), current_->source_parent}, displayed_, {}, collection_edit(painted_.history)});
        if (files->front().edit) layout->pending.insert(0);
    }
    auto prefix = files->size();
    auto ticket = worker_ticket(), revision = worker_revision(), profile = profile_generation_;
    auto reason = std::make_shared<Message>();
    dispatch([engine = worker_.get(), owner, bytes = std::move(bytes), layout, files, prefix, ticket, reason]() mutable -> int {
        ClipboardStore store;
        Worker::Job probe;
        probe.generation = ticket;
        probe.probe = true;
        if (owner) {
            if (bytes.size() < 8 || bytes.size() > X11Backend::clipboard_limit || memcmp(bytes.data(), "\x89PNG\r\n\x1a\n", 8))
                return EINVAL;
            if (!engine->decode_pixels(probe, bytes)) { *reason = probe.error; return EINVAL; }
        }
        if (int error = store.begin(owner != 0)) return error;
        Snapshot parent;
        if (!parent.capture(store.fd)) return EIO;
        std::set<std::string> known;
        for (auto &entry : *files) {
            if (!has_choice(entry)) {
                Snapshot dir;
                if (!entry.pinned.lookup(entry.path) || !dir.lookup(parent_path(entry.path), true)) return EAGAIN;
                entry.parent = dir.token();
                entry.version = entry.pinned.token();
            }
            known.insert(entry.path);
        }
        auto add = [&](const std::string &path) {
            File image(path, O_NOFOLLOW);
            Snapshot pin;
            if (!pin.capture(image.fd) || !S_ISREG(pin.info.st_mode) || pin.info.st_uid != getuid() ||
                pin.info.st_nlink != 1 || (pin.info.st_mode & 0077) || pin.info.st_size <= 0 ||
                size_t(pin.info.st_size) > X11Backend::clipboard_limit) return false;
            Entry entry{{path, pin.token(), parent.token()}, pin};
            if (!entry.accepts(pin)) return false;
            if (!owner) {
                probe.document = std::make_shared<Document>();
                probe.document->path = path;
                probe.document->expected = pin;
                probe.document->require_version = true;
                if (!engine->decode(probe)) return false;
            }
            layout->pending.insert(files->size());
            files->push_back(std::move(entry));
            return true;
        };
        if (owner) {
            if (prefix >= CollectionInput::max_records) return EFBIG;
            std::string path;
            if (int error = store.put(bytes, path)) return error;
            if (!add(path)) return EIO;
        } else {
            // A crash can leave the durable PNG ahead of its draft bitmap.
            std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(store.root.c_str()), closedir);
            if (!dir) return errno;
            while (engine->generation == ticket && files->size() < CollectionInput::max_records) {
                errno = 0;
                auto item = readdir(dir.get());
                if (!item) { if (errno) return errno; break; }
                if (!clipboard_leaf(item->d_name)) continue;
                auto path = store.root + '/' + item->d_name;
                struct stat st{};
                if (known.count(path) || !lstat((path + ".done").c_str(), &st) || errno != ENOENT) continue;
                add(path);
            }
        }
        if (files->size() == prefix) { *reason = tr("No other recoverable PNGs"); return ENOENT; }
        Session check;
        check.active = layout->active;
        check.draft.record = std::make_shared<Recovery>();
        std::string encoded;
        return check.encode(encoded, files.get()) ? 0 : EFBIG;
    }, [this, layout, original, owner, ticket, profile, revision, files, prefix, reason](int error) {
        profile_busy_ = false;
        update();
        if (closing_) return;
        if (!session_current(ticket) || revision != worker_revision() || profile != profile_generation_ ||
            (current_ && original != current_->collection) || refresh_blocked() || pending_sync_ || pending_profile_ ||
            (owner && !X11Backend::instance().selection_current(owner))) {
            if (owner && files->size() > prefix) retire_png(files->back().path);
            return (void)fail(tr("Clipboard"), tr("View or clipboard changed; import again"));
        }
        if (error) return (void)fail(tr("Clipboard"), *reason ? *reason : error == EFBIG ?
            tr("Cannot save combined collection within limits") : viewer_error(error));
        layout->files = files;
        layout->dirty = true;
        layout->notice = tr("Added PNGs: ") + std::to_string(files->size() - prefix);
        if (!current_) {
            layout->selection_owner = owner;
            if (start_open(files->front().path, files, 0, OpenMode::Merge)) loading_->layout = layout;
            return;
        }
        if (!original) {
            ++worker_->index_generation;
            index_pending_ = navigation_pending_ = false;
            folder_order_.clear();
            worker_->retire(folder_images_);
        }
        current_->collection = files;
        finish_layout(*layout);
        checkpoint_collection();
        update_title();
        layout_strip(true);
    });
    profile_busy_ = true;
    update();
} catch (const std::bad_alloc &) { fail(tr("Clipboard"), tr("Not enough memory to paste image")); }

// Retirement suppresses orphan discovery, never invalidates another window,
// named collection, trash entry or historical version referring to this ID.
void ImageViewerWindow::retire_png(const std::string &path) {
    dispatch([path] {
        ClipboardStore store;
        if (int error = store.begin(false)) return error;
        auto name = path.substr(path.rfind('/') + 1);
        if (!clipboard_leaf(name) || path != store.root + '/' + name) return EINVAL;
        int fd = openat(store.fd, (name + ".done").c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0 && errno != EEXIST) return errno;
        if (fd >= 0 && ::close(fd)) return errno;
        return fsync(store.fd) ? errno : 0;
    }, [this](int error) { if (error) fail(tr("Clipboard"), viewer_error(error)); });
}

void ImageViewerWindow::replace_png(const std::shared_ptr<Export> &output) {
    auto layout = capture_layout();
    auto files = std::make_shared<Files>(*layout->files);
    auto &entry = files->at(layout->active);
    layout->retire_png = entry.path;
    entry = {{output->target.path, output->staged, output->target.parent}, {}};
    layout->files = files;
    layout->dirty = true;
    layout->notice = tr("PNG confirmed: ") + filename_only(entry.path);
    layout->pending.erase(layout->active);
    layout->exported.erase(layout->active);
    layout->problems.erase(layout->active);
    // Re-decode the confirmed version before committing the slot. The export
    // already contains crop/rotation/resize, so it has a fresh history.
    if (start_open(entry.path, files, layout->active, OpenMode::Merge, 0, 0, {}, nullptr, true)) {
        layout->proceed = std::move(output->proceed);
        if (!layout->proceed && output->handoff) {
            auto request = std::move(output->handoff);
            request->files[request->active] = entry;
            layout->proceed = [this, request] {
                request->ticket = worker_ticket();
                request->edit = edit_generation_;
                send_transfer(request);
            };
        }
        loading_->layout = std::move(layout);
    }
}

void ImageViewerWindow::remove_image() {
    stop_slides();
    if (!current_ || !current_->collection || refresh_blocked() || profile_busy_ || pending_profile_ || pending_sync_) return;
    if (draft_.deferred) return (void)fail(tr("collection"), tr("Resolve deferred recovery edits first"));
    confirm_->present(tr("Remove from collection?"), current_label(), tr("Remove"), [this, doc = current_] {
        if (current_ != doc || refresh_blocked() || profile_busy_ || pending_profile_ || pending_sync_) return;
        auto layout = capture_layout();
        auto files = std::make_shared<Files>(*layout->files);
        const auto i = layout->active;
        if (files->at(i).clipboard_image()) layout->retire_png = files->at(i).path;
        files->erase(files->begin() + i);
        if (files->empty()) {
            checkpoint_collection(true);
            if (!layout->retire_png.empty()) retire_png(layout->retire_png);
            stop_monitor();
            ++worker_->generation;
            ++profile_generation_;
            current_.reset();
            current_file_.clear();
            directory_.clear();
            opened_list_ = {};
            merge_undo_.reset();
            slot_views_.clear();
            collection_dirty_ = unsaved_ = false;
            update_title();
            layout_strip(true);
            update();
            return;
        }
        for (auto set : {&layout->pending, &layout->exported, &layout->problems}) {
            std::set<size_t> remapped;
            for (auto pos : *set) if (pos != i) remapped.insert(pos - (pos > i));
            set->swap(remapped);
        }
        layout->files = files;
        layout->active = layout->cursor = std::min(i, files->size() - 1);
        layout->dirty = true;
        layout->notice = tr("Collection changed");
        apply_layout(layout);
    });
}
