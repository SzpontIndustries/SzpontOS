#pragma once

// The picker worker owns the handoff. Only immutable approvals and atomic
// outcomes cross back to the panel; no selection descriptor lives in a widget.
struct PickerReveal : Widget {
    using File = SzpontDesktop::DocumentLaunch::File;
    enum { Pending = -1, Changed = -2, Unknown = -3 };

    struct Group {
        std::vector<File> files;
        int invalid{};
        std::atomic<int> result{Pending};

        static bool current(const std::string &path, const file_version_t &approved) {
            file_version_t now{};
            return !szpont_lversion(path.c_str(), &now) && PickerIdentity::same(approved, now) &&
                   approved.changes == now.changes;
        }

        bool valid(const File &folder) const {
            for (const auto &file : files)
                if (!PickerIdentity::same(file.parent, folder.version) || file.parent.changes != folder.version.changes ||
                    !current(file.path, file.version)) return false;
            return current(folder.path, folder.version);
        }

        // EOF from the close-on-exec pipe acknowledges exec, not window exit.
        // Reap the short-lived intermediary only. An ambiguous receipt must
        // never cause a second launch when another directory is retried.
        int launch(const File &folder, int selection, char **argv) const {
            int status[2];
            if (pipe2(status, O_CLOEXEC)) return errno;
            pid_t child = fork();
            if (!child) {
                close(status[0]);
                auto fail = [&](int error) {
                    while (write(status[1], &error, sizeof(error)) < 0 && errno == EINTR) {}
                    _exit(127);
                };
                if (setsid() < 0) fail(errno);
                pid_t receiver = fork();
                if (receiver < 0) fail(errno);
                if (receiver) _exit(0);
                if (!valid(folder)) fail(Changed);
                if (fcntl(selection, F_SETFD, 0UL) < 0) fail(errno);
                execv(argv[0], argv);
                fail(errno);
            }
            int error = errno;
            close(status[1]);
            if (child < 0) { close(status[0]); return error; }
            int code{};
            pid_t reaped;
            do { reaped = waitpid(child, &code, 0); } while (reaped < 0 && errno == EINTR);
            ssize_t n;
            do { n = read(status[0], &error, sizeof(error)); } while (n < 0 && errno == EINTR);
            close(status[0]);
            if (n == sizeof(error)) return error;
            return !n && reaped == child && WIFEXITED(code) && !WEXITSTATUS(code) ? 0 : Unknown;
        }

        int send(const std::string &path, const std::atomic<bool> &cancel, const std::atomic<bool> &stop) const {
            if (invalid) return invalid;
            File folder{path, files.front().parent};
            char resolved[PATH_MAX];
            if (!valid(folder) || !realpath(path.c_str(), resolved) || path != resolved) return Changed;
            if (access(path.c_str(), R_OK | X_OK) || szpont_lversion(parent_dir(path).c_str(), &folder.parent))
                return errno;
            std::vector<std::string> args;
            std::vector<char *> argv;
            argv.reserve(8);
            int fd = Szponter::RevealSelection::prepare(folder, files, args);
            if (fd < 0) return errno;
            struct Selection {
                int fd;
                ~Selection() { close(fd); }
            } selection{fd};
            if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return errno;
            for (auto &arg : args) argv.push_back(arg.data());
            argv.push_back(nullptr);
            return cancel || stop ? ECANCELED : launch(folder, fd, argv.data());
        }
    };

    struct Batch {
        std::map<std::string, Group> groups;
        std::atomic<bool> cancel{}, done{};

        void add(const CollectedDocument &doc) {
            auto &group = groups[parent_dir(doc.path)];
            const auto &[file, parent] = doc.approved;
            if (file.link.inode || parent.link.inode) group.invalid = ELOOP;
            else if (!file.object.filesystem || !parent.object.filesystem) group.invalid = ENOTSUP;
            else if (!S_ISREG(file.type) || !S_ISDIR(parent.type)) group.invalid = Changed;
            group.files.push_back({doc.path, file.object, parent.object});
        }

        void run(const std::atomic<bool> &stop) {
            for (auto &[path, group] : groups) {
                if (group.result != Pending) continue;
                try {
                    group.result = cancel || stop ? ECANCELED : group.send(path, cancel, stop);
                } catch (const std::bad_alloc &) { group.result = ENOMEM; }
            }
            done = true;
        }
    };

    std::shared_ptr<Batch> batch;
    std::shared_ptr<ListBox> list{std::make_shared<ListBox>()};
    std::shared_ptr<Button> back{std::make_shared<Button>(picker_text("Cancel"))};
    std::shared_ptr<Button> retry{std::make_shared<Button>(picker_text("Retry (F5)"))};
    size_t sent{};

    PickerReveal() : Widget("PickerReveal") {
        add_child(list);
        add_child(back);
        add_child(retry);
        set_visible(false);
    }

    void display() {
        if (!batch) return;
        bool done = batch->done;
        bool failed = false;
        sent = 0;
        std::vector<ListEntry> rows;
        for (auto &[path, group] : batch->groups) {
            int result = group.result;
            if (!result) ++sent;
            else if (result != Unknown) failed = true;
            std::string text = !result ? picker_text("Szponter launched") :
                result == Pending ? picker_text("Checking documents…") :
                result == Changed ? picker_text("File or folder changed. Select again.") :
                result == ECANCELED ? picker_text("Cancelled") :
                result == Unknown ? picker_text("Szponter launch unconfirmed") : picker_error(result);
            rows.push_back({path, text + " · " + std::to_string(group.files.size()) + picker_text(" documents"),
                            result && result != Pending ? ":warning" : ":folder"});
        }
        list->set_entries(std::move(rows), true);
        back->set_text(done ? picker_text("Back") : picker_text("Cancel"));
        retry->set_enabled(done && failed);
        update();
    }

    void dismiss() {
        if (batch) batch->cancel = true;
        batch.reset();
        list->set_entries({});
        set_visible(false);
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int gap = ui_px(12), w = ui_px(150), h = ThemeManager::instance().control_height();
        int y = height() - gap - h;
        list->set_bounds({gap, gap * 2 + h, width() - 2 * gap, y - h - gap * 3});
        back->set_bounds({width() - 2 * (gap + w), y, w, h});
        retry->set_bounds({width() - gap - w, y, w, h});
    }

    void on_paint(Painter &p) override {
        if (!batch) return;
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        auto title = picker_text("Show in Szponter") + std::string(" · ") + std::to_string(sent) + "/" +
                     std::to_string(batch->groups.size());
        p.draw_text({ui_px(12), ui_px(12), width() - ui_px(24), back->height()}, title,
                    theme.title_font(), theme.text_primary());
    }
};
