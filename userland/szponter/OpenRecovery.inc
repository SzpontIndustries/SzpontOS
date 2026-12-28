// The worker owns the outcomes until join. The report retains the whole set,
// including unchecked failures, across successive selective retries.
void SzponterWindow::report_open(std::shared_ptr<OpenJob> job, std::string preference) {
    using State = OpenJob::State;
    FileOperations::Result report;
    if (job->compare) {
        report.detail = job->opened ? tr("Comparison requested", "Zlecono porównanie") : tr("Cannot compare the selected files", "Nie można porównać wybranych plików");
    } else {
        size_t delivered = 0, rejected = 0, cancelled = 0;
        job->report_rows.clear();
        for (size_t i = 0; i < job->outcomes.size(); ++i) {
            auto &row = job->outcomes[i];
            if (row.state == State::Delivered) { ++delivered; continue; }
            if (row.state == State::Pending) {
                if (job->cancelled) row.state = State::Cancelled;
                else row.reject(job->stopped.empty() ? tr("Not launched", "Nie uruchomiono") : job->stopped);
            }
            if (row.state == State::Cancelled) ++cancelled;
            else ++rejected;
            job->report_rows.push_back(i);
        }
        // Grouped execution can append hits out of order. Equal source indices
        // stay in decoder order, including identical imported coordinates.
        auto &rows = job->report_rows;
        std::stable_sort(rows.begin(), rows.end(), [&](size_t a, size_t b) {
            return job->outcomes[a].original < job->outcomes[b].original;
        });
        report.detail = tr("Opened: ", "Otwarto: ") + std::to_string(delivered) + tr(" · failed: ", " · błędy: ") + std::to_string(rejected) +
                        tr(" · cancelled: ", " · anulowano: ") + std::to_string(cancelled);
        if (job->step == OpenJob::Step::Save && preference.empty()) report.detail += tr(" · defaults saved", " · zapisano domyślne");
        if (rows.size() == 1) job->outcomes[rows.front()].marked = true;
        for (auto index : rows) report.report.push_back(job->outcomes[index].label());
    }
    report.report.insert(report.report.end(), job->failures.begin(), job->failures.end());
    if (!preference.empty()) report.report.push_back(tr("Preferences: ", "Preferencje: ") + preference);
    paste_status(report.detail + (preference.empty() ? "" : ". " + preference));
    if (report.report.empty() || editing_name() || dialog_->is_visible() || documents_->is_visible() ||
        report_->is_visible() || closing_) return;
    show_report(std::move(report));
    if (job->compare) return;
    open_report_ = job;
    if (job->step == OpenJob::Step::Save && job->result.status == OpenJob::Registry::UpdateStatus::Conflict &&
        job->result.current.valid()) {
        report_->undo_confirmed->set_text(tr("Replace default", "Zastąp domyślną"));
        report_->undo_confirmed->set_visible(true);
    }
    if (!job->report_rows.empty()) {
        report_->toggle_open = [this](size_t line) {
            if (!open_report_ || line >= open_report_->report_rows.size()) return;
            auto &row = open_report_->outcomes[open_report_->report_rows[line]];
            row.marked = !row.marked;
            report_->lines[line][1] = row.marked ? 'x' : ' ';
            report_->arrange(report_->bounds());
            report_->update();
        };
        report_->retry->set_text(tr("Retry selected", "Ponów wybrane"));
        report_->retry->set_visible(true);
        report_->discard->set_text(tr("Open selected with…", "Otwórz wybrane w…"));
        report_->discard->set_visible(true);
        report_->redirect->set_text(tr("Locate current file…", "Znajdź bieżący plik…"));
        report_->redirect->set_visible(true);
        report_->summary += tr(" · Enter to mark", " · Enter zaznacza");
    }
    report_->arrange(report_->bounds());
    report_->rows->set_selected(0);
    update();
}

void SzponterWindow::retry_open(bool choose) {
    auto previous = open_report_;
    if (!previous || closing_ || opening_ || waiting_ || executor_.active() ||
        (manifest_picker_ && manifest_picker_->is_visible())) return;
    if (!valid_open(*previous)) {
        report_->summary = tr("Folder changed. Refresh and select again.", "Katalog zmieniony. Odśwież i wybierz ponownie.");
        return update();
    }
    auto job = std::make_shared<OpenJob>();
    for (auto index : previous->report_rows) {
        auto &row = previous->outcomes[index];
        if (!row.marked || row.state == OpenJob::State::Delivered) continue;
        row.item = job->items.size();
        job->active.push_back(index);
        job->items.push_back(*row.source);
        auto &item = job->items.back();
        item.occurrences.reset(); // Never expand a single failed point back to the whole search.
        item.match_line = row.line;
        item.match_column = row.column;
        item.nano_column = row.nano;
        row.state = OpenJob::State::Pending;
        row.reason.clear();
        row.application.clear();
    }
    if (job->items.empty()) {
        report_->summary = tr("Press Enter or double-click to mark records first.", "Najpierw zaznacz wpisy klawiszem Enter lub dwuklikiem.");
        return update();
    }
    job->outcomes = std::move(previous->outcomes);
    job->position_source = previous->position_source;
    job->directory = previous->directory;
    job->cwd = previous->cwd;
    job->navigation = previous->navigation;
    job->retrying = true;
    job->choose = choose;
    report_->done->on_click();
    cancel_open();
    job->id = open_id_;
    queue_open(std::move(job));
}

void SzponterWindow::locate_open() {
    int selected = report_->rows->selected();
    if (!open_report_ || closing_ || selected < 0 || size_t(selected) >= report_->line_numbers.size() ||
        (manifest_picker_ && manifest_picker_->is_visible())) return;
    auto line = report_->line_numbers[selected];
    if (line >= open_report_->report_rows.size()) return;
    manifest_picker_ = std::make_shared<FilePicker>(tr("Locate moved document", "Znajdź przeniesiony dokument"), false, "", this);
    manifest_picker_->set_multiple(true); // on_paths includes both approved versions.
    std::weak_ptr<OpenJob> owner = open_report_;
    manifest_picker_->on_paths.connect([this, owner, line](const std::vector<FilePicker::OpenFile> &files) {
        auto job = owner.lock();
        if (!job || job != open_report_ || !valid_open(*job)) return;
        auto reject = [this] {
            report_->summary = tr("Choose one readable, unlinked document outside Trash.", "Wybierz jeden czytelny dokument bez dowiązań poza koszem.");
            update();
        };
        if (files.size() != 1) return reject();
        const auto &file = files.front();
        struct stat st{};
        char resolved[PATH_MAX];
        if (!DocumentManifest::valid(file.path) || protected_path(file.path) || !realpath(file.path.c_str(), resolved) ||
            file.path != resolved || lstat(resolved, &st) || !S_ISREG(st.st_mode) || access(resolved, R_OK) ||
            !DocumentManifest::current(file)) return reject();
        auto &row = job->outcomes[job->report_rows[line]];
        auto name = file.path.substr(file.path.rfind('/') + 1);
        auto type = file_type(name, st.st_mode);
        if (type == FileType::DesktopApp || type == FileType::Executable) return reject();
        FileItem item{name, file.path, type, st.st_mode, size_t(st.st_size)};
        item.version = file.version;
        item.parent = file.parent;
        item.modified = st.st_mtim;
        item.record = row.source->record;
        row.source = std::make_shared<FileItem>(std::move(item));
        row.target.reset();
        row.relocated = row.marked = true;
        row.nano = 0;
        row.application.clear();
        row.reason = tr("Verify on retry", "Sprawdź przy ponowieniu");
        report_->lines[line] = row.label();
        report_->summary = tr("Location selected. Retry to verify and open marked records.", "Wybrano lokalizację. Ponów, aby sprawdzić i otworzyć zaznaczone wpisy.");
        report_->arrange(report_->bounds());
        update();
    });
    manifest_picker_->show();
}
