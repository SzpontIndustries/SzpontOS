// Included inside namespace Szponter. Keep the reviewed paths independent of
// the live list: a refresh can reorder or remove rows while the report is open.
struct SzponterWindow::TerminalPlan {
    // XdgApp accepts 128 arguments, including argv[0] and --no-restore.
    static constexpr size_t max_tabs = 126;
    struct Location {
        std::string path;
        file_version_t identity{};
        file_version_t link{};
        dev_t device{};
        ino_t inode{};
    };

    std::string program = SzpontDesktop::DesktopConfig::load().terminal;
    bool native = program == "/usr/bin/szponterm" || program == "/bin/szponterm";
    std::vector<Location> locations; // Include aliases in the final availability check.
    std::vector<std::string> tabs;

    static std::string display(const std::string &path) {
        return Utf8::valid(path) && path.find_first_of("\r\n\t%") == path.npos
            ? path : FileOperations::encode_path(path);
    }

    std::string check(const SzponterWindow &window, Location &location) const {
        const char *path = location.path.c_str();
        char resolved[PATH_MAX];
        if (!realpath(path, resolved)) return strerror(errno);
        if (window.protected_path(resolved)) return "Lokalizacja w Koszu";
        // Szponterm stores the resolved cwd in a 256-byte buffer.
        if (native && std::strlen(resolved) > 255) return "Zbyt długa ścieżka dla Szponterm";
        if (access(path, X_OK)) return strerror(errno);
        file_version_t now{};
        if (!directory_version(location.path, now)) return strerror(errno);
        if (!now.filesystem || !now.generation) return "Nie można potwierdzić tożsamości katalogu";
        file_version_t entry{};
        if (szpont_lversion(path, &entry)) return strerror(errno);
        if (location.link.filesystem) {
            struct stat target{};
            if (stat(path, &target)) return strerror(errno);
            if (!same_object(entry, location.link) || target.st_dev != location.device ||
                target.st_ino != location.inode) return "Zmienione dowiązanie lub cel";
            // The scan records the link itself. Pin the followed directory at preview time.
            if (!location.identity.filesystem) location.identity = now;
        } else if (!same_object(entry, now)) return "Katalog zastąpiono dowiązaniem";
        if (!same_object(location.identity, now)) return "Podmieniony katalog";
        return {};
    }
};

void SzponterWindow::open_terminal(bool selection) {
    if (!current_directory()) return unavailable();
    error_.clear();
    auto plan = std::make_shared<TerminalPlan>();
    if (!selection) {
        plan->tabs.push_back(current_path_);
        return launch_terminal(std::move(plan));
    }
    if (closing_ || request_ || editing_name() || executor_.active() || waiting_ || report_->is_visible()) return;
    if (in_trash()) return paste_status("Najpierw przywróć elementy z Kosza.");
    if (selected_.empty()) return paste_status("Zaznacz katalogi lub dokumenty.");

    FileOperations::Result preview;
    std::map<std::string, file_version_t> parents;
    std::set<std::tuple<uint64_t, uint64_t, uint64_t>> identities;
    bool failed = false;
    auto fail = [&](const std::string &path, const std::string &reason) {
        failed = true;
        preview.report.push_back(reason + ": " + TerminalPlan::display(path));
    };
    size_t found = 0;
    for (auto row : visible_) {
        const auto &item = files_[row];
        auto it = selected_.find(item.row_key());
        if (it == selected_.end()) continue;
        ++found;
        if (!same_object(it->second, item.version) || !still_present(item) || item.broken_symlink ||
            (item.type != FileType::Directory && !S_ISREG(item.mode))) {
            fail(item.full_path, "Niedostępny, podmieniony lub nieobsługiwany element");
            continue;
        }
        TerminalPlan::Location location;
        if (item.type == FileType::Directory) {
            location.path = item.full_path;
            if (item.is_symlink) {
                location.link = item.version;
                location.device = item.target_device;
                location.inode = item.target_inode;
            } else location.identity = item.version;
        } else {
            location.path = DocumentManifest::folder(item.full_path);
            location.identity = item.parent;
            auto [parent, inserted] = parents.emplace(location.path, item.parent);
            if (!inserted) {
                if (!same_object(parent->second, item.parent)) fail(location.path, "Podmieniony katalog");
                continue;
            }
        }
        auto problem = plan->check(*this, location);
        if (!problem.empty()) {
            fail(location.path, problem);
            continue;
        }
        const auto &id = location.identity;
        if (identities.emplace(id.filesystem, id.inode, id.generation).second) {
            if (plan->tabs.size() == TerminalPlan::max_tabs)
                return paste_status("Za dużo lokalizacji — wybierz maksymalnie " + std::to_string(TerminalPlan::max_tabs));
            plan->tabs.push_back(location.path);
            preview.report.push_back(std::to_string(plan->tabs.size()) + ". " + TerminalPlan::display(location.path));
        }
        plan->locations.push_back(std::move(location));
    }
    if (found != selected_.size()) return paste_status("Zaznaczenie uległo zmianie. Zaznacz elementy ponownie.");
    const bool unsupported = !plan->native && plan->tabs.size() > 1;
    if (failed) preview.detail = "Nie można otworzyć zestawu — sprawdź lokalizacje";
    else if (unsupported)
        preview.detail = "Wiele kart wymaga Szponterm. Wybierz jedną lokalizację.";
    else preview.detail = plan->native ? "Szponterm — liczba kart: " + std::to_string(plan->tabs.size())
                                       : "Terminal: " + TerminalPlan::display(plan->program);
    show_report(std::move(preview), {});
    if (failed || unsupported) return;
    terminal_plan_ = std::move(plan);
    report_->done->set_text("Anuluj");
    report_->retry->set_text("Otwórz");
    report_->retry->set_visible(true);
}

void SzponterWindow::launch_terminal(std::shared_ptr<TerminalPlan> plan) {
    if (closing_ || plan->tabs.empty()) return;
    FileOperations::Result failures;
    for (auto &location : plan->locations) {
        auto problem = plan->check(*this, location);
        if (!problem.empty()) failures.report.push_back(problem + ": " + TerminalPlan::display(location.path));
    }
    if (!failures.report.empty()) {
        failures.detail = "Nie uruchomiono terminala — lokalizacje zmieniły się po podglądzie";
        return show_report(std::move(failures), {});
    }
    std::vector<std::string> args{plan->program};
    if (plan->native) {
        args.push_back("--no-restore");
        for (const auto &path : plan->tabs) args.push_back("--working-directory=" + path);
    }
    if (SzpontDesktop::XdgApp::launch_command(std::move(args), plan->tabs.front()) < 0) {
        error_ = std::string("Could not launch terminal: ") + strerror(errno);
        update();
    }
}
