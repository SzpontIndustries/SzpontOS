#include <SzpontSession/zone_catalog.h>
#include "install_gui_widgets.h"
#include <SzpontSession/install_session.h>
#include <cstdio>
#include <cstdlib>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

using namespace SzpontUI;
using namespace Installer;

class InstallerWindow final : public Window {
    enum Page { Welcome, Language, Keyboard, Zone, Host, Profile, Select, Checking, Account, Confirm, Recovery, Installing, Finished, Unavailable };
    Page page = Welcome;
    install_config_t config = install_config_defaults();
    install_account_t saved_account{};
    std::shared_ptr<ListBox> choices[3];
    std::vector<std::string> zones, matches;
    std::shared_ptr<TextBox> zone_search = std::make_shared<TextBox>();

    void filter_zones(std::string query) {
        std::replace(query.begin(), query.end(), ' ', '_');
        std::vector<ListEntry> rows;
        matches.clear();
        int selected = 0;
        for (const auto &name : zones) {
            if (!query.empty() && !strcasestr(name.c_str(), query.c_str())) continue;
            if (name == config.timezone) selected = static_cast<int>(matches.size());
            matches.push_back(name);
            rows.push_back({name, {}, {}});
        }
        choices[Zone - Language]->set_entries(std::move(rows));
        choices[Zone - Language]->set_selected(selected);
    }

    std::shared_ptr<TextBox> hostname = std::make_shared<TextBox>();
    bool fullscreen;
    bool power_requested = false;
    bool existing() const { return view.mode != GUI_FRESH; }
    bool reinstalling() const { return view.mode == GUI_REINSTALL; }
    bool recovering() const { return view.mode == GUI_RECOVER; }
    bool finalizing = false;
    bool automatic_inspection = false;
    bool repaired_esp = false;
    int scanning = -1;
    bool refused = false;
    std::vector<ListEntry> candidates;
    std::vector<std::string> refusals;
    install_view_t view{};
    install_gui_controller_t *controller = nullptr;
    install_gui_update_t progress{};
    int64_t started = 0;
    int children_count = 0;
    std::string path, status, advice, command;
    Rect panel, body, partition_area;
    std::unique_ptr<BitmapSurface> wallpaper;
    std::shared_ptr<DriveList> disks = std::make_shared<DriveList>();
    std::shared_ptr<PartitionList> partitions = std::make_shared<PartitionList>();
    std::shared_ptr<Profiles> profiles = std::make_shared<Profiles>();
    std::shared_ptr<CheckBox> replace = std::make_shared<CheckBox>("Replace existing partitions");
    std::shared_ptr<Button> refresh = std::make_shared<Button>("Refresh (F5)");
    std::shared_ptr<DiskConfirmation> confirmation = std::make_shared<DiskConfirmation>();
    std::shared_ptr<TextBox> root_size = std::make_shared<TextBox>();
    std::shared_ptr<CheckBox> separate_home = std::make_shared<CheckBox>("Separate /home");
    std::shared_ptr<TextBox> full_name = std::make_shared<TextBox>();
    std::shared_ptr<TextBox> username = std::make_shared<TextBox>();
    std::shared_ptr<TextBox> password = std::make_shared<TextBox>();
    std::shared_ptr<TextBox> repeat = std::make_shared<TextBox>();
    std::shared_ptr<Button> review = std::make_shared<Button>("Check disk");
    std::shared_ptr<Button> repair = std::make_shared<Button>("Napraw SzpontOS");
    std::shared_ptr<Button> reinstall = std::make_shared<Button>("Reinstall, keep /home");
    std::shared_ptr<Button> recover = std::make_shared<Button>("Recover installation");
    std::shared_ptr<ListBox> kept_accounts = std::make_shared<ListBox>();
    std::shared_ptr<Button> install = std::make_shared<Button>("Erase and install");
    std::shared_ptr<Button> back = std::make_shared<Button>();
    std::shared_ptr<Button> power = std::make_shared<Button>("Power off");

    bool compact() const { return panel.height < ui_px(570); }
    bool working() const { return page == Installing || page == Checking; }
    bool desktop() const { return profiles->selected() == PROFILE_DESKTOP; }
    bool verified_disk() const {
        return page == Recovery && progress.success && progress.recovery.state == RECOVERY_VERIFIED;
    }
    bool confirming() const {
        return page == Confirm || (page == Recovery && progress.success && progress.recovery.allowed);
    }

    void show_page(Page next) {
        page = next;
        set_focused_widget(nullptr);
        disks->set_visible(page == Select);
        partitions->set_visible(page == Select);
        for (int i = 0; i < 3; ++i) choices[i]->set_visible(page == Language + i);
        hostname->set_visible(page == Host);
        zone_search->set_visible(page == Zone);
        profiles->set_visible(page == Profile);
        repair->set_visible(page == Welcome);
        reinstall->set_visible(page == Welcome);
        recover->set_visible(page == Welcome);
        bool staged = progress.recovery.state == RECOVERY_ESP_THEN_RUNTIME && progress.recovery.allowed == RECOVER_ESP;
        bool runtime = page == Recovery && (progress.recovery.allowed == RECOVER_RUNTIME || staged);
        kept_accounts->set_visible((page == Confirm && reinstalling()) || runtime);
        if (runtime) {
            std::vector<ListEntry> rows;
            const auto &plan = progress.recovery.runtime;
            if (!plan.count) rows.push_back({"Verification and cleanup only", {}, {}});
            for (unsigned i = 0; i < plan.count; ++i)
                rows.push_back({std::string(staged ? "Later: replace " : "Replace ") + install_gui_runtime_path(controller, i), {}, {}});
            kept_accounts->set_entries(std::move(rows));
        }
        replace->set_visible(!existing() && page == Select && children_count > 0);
        refresh->set_text(page == Recovery ? "Inspect again" : "Refresh (F5)");
        refresh->set_visible(page == Select || page == Recovery);
        root_size->set_visible(!existing() && page == Select);
        separate_home->set_visible(!existing() && page == Select);
        for (auto &field : {full_name, username, password, repeat}) field->set_visible(page == Account);
        password->clear();
        repeat->clear();
        review->set_text(page == Account ? "Review installation" : page == Select ? (recovering() ? "Inspect disk" : "Check disk") : "Next");
        review->set_visible(page <= Select || page == Account);
        review->set_enabled(page != Select || (view.selected && !refused));
        confirmation->clear();
        confirmation->set_visible(confirming());
        install->set_visible(confirming());
        if (confirming()) install->set_text(page == Recovery ? install_gui_describe(&progress.recovery).action :
            finalizing ? "Clear record" : reinstalling() ? "Reinstall system" : existing() ? "Repair UEFI boot" : "Erase and install");
        install->set_enabled(false);
        back->set_visible(page != Installing);
        back->set_text(page == Finished || page == Unavailable ? "Close" : page == Welcome || working() ? "Cancel" : "Back");
        power->set_text(existing() ? "Restart" : "Power off");
        power->set_visible(verified_disk() || (page == Finished && progress.success && (fullscreen || existing())));
        if (page >= Language && page <= Zone) set_focused_widget(choices[page - Language].get());
        if (page == Zone) set_focused_widget(zone_search.get());
        if (page == Host) set_focused_widget(hostname.get());
        if (page == Profile) set_focused_widget(profiles.get());
        if (page == Select) set_focused_widget(disks.get());
        if (page == Account) set_focused_widget(full_name.get());
        if (confirming()) set_focused_widget(confirmation.get());
        else if (page == Recovery) set_focused_widget(refresh.get());
        if (page == Finished || page == Unavailable) set_focused_widget(back.get());
        update();
    }

    void notice(std::string message = {}, std::string help = {}, std::string diagnostic = {}) {
        status = std::move(message);
        advice = std::move(help);
        command = std::move(diagnostic);
        update();
    }

    void select_disk(int index) {
        automatic_inspection = false;
        repaired_esp = false;
        view.selected = install_disk_at(&view, index);
        view.replace_partitions = false;
        replace->set_checked(false);
        path = view.selected ? std::string("/dev/") + view.selected->name : "";
        std::vector<ListEntry> rows;
        for (int i = 0; view.selected && i < view.count; ++i) {
            const auto &part = view.devices[i];
            if (part.disk != view.selected) continue;
            rows.push_back({std::string("/dev/") + part.name + "    " + capacity(part.size) +
                            (!strcmp(part.mounted, "1") ? "    Mounted" : !strcmp(part.mode, "ro") ? "    Read only" : ""),
                            part.partuuid[0] ? part.partuuid : "No partition ID", {}});
        }
        children_count = static_cast<int>(rows.size());
        partitions->load(std::move(rows), view.selected != nullptr);
        replace->set_visible(!existing() && page == Select && children_count > 0);
        refused = existing() && index >= 0 && index < static_cast<int>(refusals.size()) && !refusals[index].empty();
        if (refused) {
            review->set_enabled(false);
            return notice(refusals[index], "Choose another installation or refresh the disk list.");
        }
        review->set_enabled(view.selected != nullptr);
        notice();
    }

    void reload(bool initial = false) {
        auto mode = view.mode;
        install_refresh(&view, nullptr);
        view.mode = mode;
        candidates.clear();
        refusals.clear();
        profiles->configure(view.desktop, initial);
        std::vector<ListEntry> entries;
        for (int i = 0; i < view.count; ++i) {
            const auto &d = view.devices[i];
            if (d.is_partition) continue;
            const char *state = strcmp(d.mounted, "0") ? (!strcmp(d.mounted, "1") ? "Mounted" : "Mount unknown") :
                                !strcmp(d.mode, "rw") ? "Writable" : !strcmp(d.mode, "ro") ? "Read only" : "Access unknown";
            entries.push_back({std::string("/dev/") + d.name + "    " + capacity(d.size) + "    " + state,
                               std::string(d.model[0] ? d.model : "Unknown model") + "   /   " +
                               std::to_string(d.sector) + " B sectors", {}});
        }
        const int index = initial && !entries.empty() ? 0 : -1;
        if (existing() && !recovering() && !entries.empty()) {
            scanning = 0;
            return scan_next();
        }
        disks->load(std::move(entries), install_disk_at(&view, 0));
        disks->set_selected(index);
        select_disk(index);
        if (!install_disk_at(&view, 0))
            notice(view.count < 0 ? "Cannot read the disk inventory." : "No installation disk detected.",
                   "Connect a writable disk and refresh. In QEMU use make run-installer-desktop.");
        else if (index < 0) notice("Select a target disk to continue.");
        if (existing()) show_page(Select);
        set_focused_widget(disks.get());
    }

    // Serialize probes: all workers use the same private Ext2 mountpoint.
    void scan_next() {
        while (const auto *disk = install_disk_at(&view, scanning)) {
            view.selected = disk;
            path = std::string("/dev/") + disk->name;
            const char *error = nullptr;
            controller = install_gui_preflight(&view, PROFILE_CLI, Application::instance()->backend().connection_fd(), &error);
            if (controller) {
                show_page(Checking);
                return watch();
            }
            candidates.push_back({path, "Check unavailable", {}});
            refusals.emplace_back(error ? error : "Cannot start installation check.");
            ++scanning;
        }
        scanning = -1;
        int selected = 0;
        for (int i = 0; i < static_cast<int>(refusals.size()); ++i)
            if (refusals[i].empty()) { selected = i; break; }
        disks->load(std::move(candidates), nullptr);
        disks->set_selected(selected);
        select_disk(selected);
        show_page(Select);
    }

    void return_to_selection(const std::string &message, bool stale = false,
                             const std::string &help = {}, const std::string &diagnostic = {}) {
        install_gui_finish(controller);
        controller = nullptr;
        if (stale && existing()) return reload();
        if (stale) reload();
        notice(message, help, diagnostic);
        show_page(Select);
        fprintf(stderr, "GUI select %s: %s\n", path.c_str(), status.c_str());
    }

    // Called only after reaping the previous worker. Keep just the path as
    // a lookup key; never carry a write permission across an enumeration.
    void reinspect() {
        std::string target = path;
        bool automatic = progress.reinspect;
        bool repaired = automatic && progress.success && (progress.recovery.state == RECOVERY_REINSTALL_ESP ||
                                                          progress.recovery.state == RECOVERY_FRESH_ESP ||
                                                          progress.recovery.state == RECOVERY_ESP_THEN_RUNTIME);
        install_gui_finish(controller);
        controller = nullptr;
        scanning = -1;
        finalizing = false;
        progress = {};
        view.mode = GUI_RECOVER;
        reload();
        for (int i = 0; const auto *disk = install_disk_at(&view, i); ++i) {
            if (target != std::string("/dev/") + disk->name) continue;
            disks->set_selected(i);
            select_disk(i);
            automatic_inspection = automatic;
            repaired_esp = repaired;
            return start_check();
        }
        notice("Cannot inspect " + target + ". Refresh and select the disk again.", "No recovery writes allowed.");
    }

    void completed() {
        if (progress.reinspect) return reinspect();
        if (recovering() && page == Checking) return show_page(Recovery);
        const auto &preview = progress.preview;
        if (scanning >= 0) {
            std::string reason = progress.success ? "" : preview.status[0] ? preview.status : progress.message;
            std::string system = progress.binding.profile == PROFILE_DESKTOP ? "SzpontOS Desktop" : "SzpontOS CLI";
            if (progress.prepared.action == REINSTALL_FINALIZE) system += " / Cleanup only";
            if (progress.prepared.action == REINSTALL_RESUME) system += " / Interrupted";
            candidates.push_back({path + "    " + capacity(view.selected->size),
                                  progress.success ? system + "    " + progress.root_path : reason, {}});
            refusals.push_back(reason);
            install_gui_finish(controller);
            controller = nullptr;
            ++scanning;
            return scan_next();
        }
        if (page == Installing) {
            if (progress.safe_to_reselect)
                return return_to_selection(progress.message, true, progress.outcome,
                    preview.advice[0] ? preview.advice : "Select the disk again and review the installation.");
            return show_page(Finished);
        }
        if (!progress.success) {
            std::string help = preview.advice[0] ? preview.advice : progress.outcome;
            if (preview.refusal == REFUSAL_PARTITIONS)
                help = "Choose another disk or select Replace existing partitions to erase this one.";
            return return_to_selection(preview.status[0] ? preview.status : progress.message,
                                       preview.stale, help, preview.command);
        }
        if (!progress.plan.sector || !progress.plan.total)
            return return_to_selection("No verified partition layout was returned. Check the disk again.");
        finalizing = reinstalling() && progress.prepared.action == REINSTALL_FINALIZE;
        if (reinstalling()) {
            std::vector<ListEntry> rows;
            std::string accounts = progress.prepared.accounts;
            if (progress.prepared.pending_accounts && !finalizing)
                rows.push_back({"Verified pending account changes included", {}, {}});
            size_t start = 0;
            for (;;) {
                size_t end = accounts.find(", ", start);
                rows.push_back({accounts.substr(start, end - start), {}, {}});
                if (end == std::string::npos) break;
                start = end + 2;
            }
            kept_accounts->set_entries(std::move(rows));
        }
        show_page(existing() ? Confirm : Account);
    }

    void prepare_account() {
        if (page != Account) return;
        for (const auto &field : {full_name, username, password, repeat}) {
            if (field->text().find('\0') != std::string::npos)
                return notice("Remove invalid characters from the account fields.");
        }
        if (!password->text().empty() || !repeat->text().empty() || !saved_account.hash[0] ||
            username->text() != saved_account.name || full_name->text() != saved_account.full_name) {
            saved_account = {};
            const char *error = install_account_prepare(&saved_account, username->text().c_str(), full_name->text().c_str(),
                                                        password->text().c_str(), repeat->text().c_str());
            password->clear();
            repeat->clear();
            if (error) {
                saved_account = {};
                password->set_focus();
                return notice(error);
            }
        }
        if (!install_gui_account(controller, &saved_account)) return return_to_selection("Check the disk again.");
        notice();
        show_page(Confirm);
        fprintf(stderr, "GUI confirm %s\n", path.c_str());
    }

    void receive(int fd) {
        pollfd pipe{fd, POLLIN, 0};
        do {
            bool ready = install_gui_receive_async(controller, &progress);
            if (fd >= 0 && install_gui_fd(controller) < 0) Application::instance()->unwatch_fd(fd);
            if (!ready) break;
            fprintf(stderr, "GUI %s %s\n", progress.message, progress.outcome);
            if (progress.final) return completed();
        } while (fd >= 0 && poll(&pipe, 1, 0) > 0);
        update(body);
    }

    void watch() {
        status.clear();
        started = install_monotonic_ms();
        progress = {};
        int fd = install_gui_fd(controller);
        Application::instance()->watch_fd(fd, [this, fd] { receive(fd); });
    }

    void start_check() {
        if (page != Select || !view.selected || refused) return;
        view.layout = {};
        view.config = existing() ? nullptr : &config;
        const auto &size = root_size->text();
        if (!existing() && (size.find('\0') != std::string::npos || (!size.empty() && !install_parse_root(size.c_str(), &view.layout))))
            return notice("Enter a positive root size in MiB or max.");
        view.layout.separate_home = !existing() && separate_home->is_checked();
        view.replace_partitions = !existing() && children_count && replace->is_checked();
        const char *error;
        controller = install_gui_preflight(&view, existing() ? PROFILE_CLI : profiles->selected(), Application::instance()->backend().connection_fd(), &error);
        if (!controller) return notice(error ? error : "Cannot start the disk and source checks.");
        fprintf(stderr, "GUI checking %s profile=%s\n", path.c_str(), recovering() ? "recovery" : reinstalling() ? "reinstall" : existing() ? "repair" : desktop() ? "desktop" : "cli");
        if (view.replace_partitions) fprintf(stderr, "GUI replacement requested %s partitions=%d\n", path.c_str(), children_count);
        show_page(Checking);
        watch();
    }

    void confirm() {
        if (!confirming()) return;
        if (confirmation->text() != path)
            return return_to_selection("Request failed: confirmation did not match");
        const char *error;
        if (!install_gui_install(controller, confirmation->text().c_str(), &error))
            return return_to_selection(error ? error : "Cannot start installation. Run the check again.");
        show_page(Installing);
        watch();
    }

    void advance() {
        if (page == Account) return prepare_account();
        if (page == Select) return start_check();
        if (page > Profile) return;
        if (page >= Language && page <= Zone) {
            int index = choices[page - Language]->selected();
            if (index < 0) return notice("Select an option to continue.");
            if (page == Language) strcpy(config.language, install_languages[index]);
            if (page == Keyboard) strcpy(config.keyboard, install_keyboards[index]);
            if (page == Zone) {
                strcpy(config.timezone, matches.at(index).c_str());
                if (auto error = install_config_error(&config)) return notice(error);
            }
        }
        if (page == Host) {
            const auto &name = hostname->text();
            if (name.size() >= sizeof(config.hostname) || name.find('\0') != std::string::npos)
                return notice("Enter a computer name of at most 63 characters.");
            strcpy(config.hostname, name.c_str());
            if (auto error = install_config_error(&config)) return notice(error);
        }
        notice();
        show_page(static_cast<Page>(page + 1));
    }

    void go_back() {
        if (page == Recovery) return return_to_selection("Select a disk for a new read-only inspection.");
        if (existing() && page == Confirm) return return_to_selection("Select an existing installation.");
        if (existing() && page == Select) {
            view.mode = GUI_FRESH;
            finalizing = false;
            reload(true);
            return show_page(Welcome);
        }
        if (page == Confirm) return show_page(Account);
        if (page == Account) return return_to_selection("Check the disk again after editing your choices.");
        if (page > Welcome && page <= Select) {
            notice();
            return show_page(static_cast<Page>(page - 1));
        }
        close();
    }

    void header(Painter &p) const {
        auto &t = current_theme();
        int cy = panel.y + (compact() ? ui_px(28) : ui_px(36));
        p.draw_bitmap({body.x, cy - ui_px(17)}, app_icon("szpont", "szpont", ui_px(34)));
        label(p, {body.x + ui_px(44), cy - ui_px(18), ui_px(205), ui_px(36)}, "SzpontOS Installer",
              t.title_font().with_size(ui_px(17)), t.text_primary());
        const char *steps[] = {existing() ? "Disk" : "Setup", existing() ? "Check" : "Account", "Review", recovering() ? "Recover" : reinstalling() ? "Reinstall" : existing() ? "Repair" : "Install", "Finish"};
        int current = page == Account || (existing() && page == Checking) ? 1 : page == Confirm || page == Recovery ? 2 : page == Installing ? 3 : page == Finished ? 4 : 0;
        int step = std::min(ui_px(115), (body.width - ui_px(208)) / 5);
        for (int i = 0; i < 5 && step > ui_px(86); ++i) {
            int x = body.right() - (5 - i) * step + ui_px(15);
            marker(p, {x, cy - ui_px(12), ui_px(24), ui_px(24)}, i + 1, i == current,
                   i < current && (i < 3 || progress.success));
            label(p, {x + ui_px(31), cy - ui_px(14), step - ui_px(32), ui_px(28)}, steps[i],
                  t.default_font(), i == current ? t.text_primary() : t.text_secondary());
        }
        p.fill_rect({panel.x, 2 * cy - panel.y, panel.width, 1}, t.surface_border());
        p.fill_rect({panel.x, body.bottom() + ui_px(10), panel.width, 1}, t.surface_border());
    }

    void title(Painter &p, std::string_view text, const std::string &subtitle) const {
        auto &t = current_theme();
        label(p, {body.x, body.y, body.width, ui_px(34)}, text,
              t.title_font().with_size(ui_px(compact() ? 22 : 26)), t.text_primary());
        label(p, {body.x, body.y + ui_px(36), body.width, ui_px(22)}, subtitle, t.default_font(), t.text_secondary());
    }

    std::string target_summary() const {
        if (recovering()) return path + "    /    " + capacity(view.selected->size) + "    /    " + view.selected->model;
        if (existing()) return path + "    /    " + capacity(view.selected->size) + (reinstalling() ? "    /    Keep /home" : "    /    UEFI boot repair");
        return std::string(desktop() ? "Desktop" : "Command line") + "    /    " + path + "    /    " +
               capacity(view.selected->size) + (view.selected->model[0] ? std::string("    /    ") + view.selected->model : "");
    }

    void paint_selection(Painter &p) const {
        auto &t = current_theme();
        if (recovering()) title(p, "Recover installation", "Select a disk to inspect its UEFI installation and transaction record without writing.");
        else if (existing()) title(p, reinstalling() ? "Reinstall SzpontOS" : "Napraw SzpontOS", "Select the disk with your existing CLI or Desktop installation and check it.");
        else title(p, "Install SzpontOS", "Root: enter MiB or max. Separate /home uses the remainder.");
        auto heading = t.default_font().with_weight(FontWeight::Bold);
        Rect left = disks->bounds();
        int y = left.y - ui_px(28);
        label(p, {left.x, y, left.width, ui_px(22)}, "Target disk", heading, t.text_primary());
        label(p, {partition_area.x, y, partition_area.width, ui_px(22)}, "Current partitions", heading, t.text_primary());
        if (view.selected && strcmp(view.selected->table, "unrecognized"))
            label(p, {partition_area.x, y, partition_area.width, ui_px(22)}, view.selected->table,
                  t.caption_font(), t.text_secondary(), TextAlignment::Right);
        int top = body.bottom() - ui_px(62);
        if (!status.empty()) {
            label(p, {body.x, top, body.width, ui_px(20)}, status, t.default_font(), t.warning());
            label(p, {body.x, top + ui_px(20), body.width, ui_px(18)}, advice, t.caption_font(), t.text_secondary());
            label(p, {body.x, top + ui_px(38), body.width, ui_px(18)}, command, t.mono_font(), t.text_secondary());
        } else {
            std::string hint = "Review the partition plan before any data is written.";
            if (recovering()) hint = "Only a verified recovery action can be confirmed after inspection.";
            else if (reinstalling()) hint = "Check accounts and separate /home without writing. Reinstall replaces root and ESP.";
            else if (existing()) hint = "Check the installation without writing. Repair replaces only the EFI partition contents.";
            else if (children_count) hint = replace->is_checked() ? "All partitions on " + path + " will be removed during installation."
                : "For a full erase select Replace existing partitions. To keep /home, return to Welcome.";
            if (view.selected && strcmp(view.selected->mode, "rw")) hint = "Choose a disk with write access.";
            if (view.selected && strcmp(view.selected->mounted, "0")) hint = "Choose an unmounted disk.";
            draw_symbol(p, Symbol::Info, {body.x, top + ui_px(16), ui_px(20), ui_px(20)}, t.accent());
            label(p, {body.x + ui_px(29), top + ui_px(10), body.width - ui_px(29), ui_px(32)}, hint,
                  t.default_font(), replace->is_checked() ? t.warning() : t.text_secondary());
        }
    }

    void paint_recovery(Painter &p) const {
        auto &t = current_theme();
        const auto &r = progress.recovery;
        auto description = install_gui_describe(&r);
        title(p, progress.success ? description.state : "Inspection failed", target_summary());
        int y = body.y + ui_px(65);
        int row = std::min(ui_px(31), (body.height - ui_px(152)) / 7);
        auto line = [&](const std::string &text, Color color) {
            label(p, {body.x, y, body.width, row}, text, t.default_font(), color);
            y += row;
        };
        line(description.checks, t.text_primary());
        if (r.allowed == RECOVER_RUNTIME || (r.allowed == RECOVER_ESP && r.state == RECOVERY_ESP_THEN_RUNTIME)) {
            y = kept_accounts->pos().y + kept_accounts->height();
            line(std::string("Root PARTUUID=") + r.root_id, t.text_secondary());
            if (repaired_esp && r.state == RECOVERY_RUNTIME)
                line("ESP verified. Confirm runtime repair separately to finish recovery.", t.success());
            else if (automatic_inspection) line("These results are from a new disk inspection.", t.warning());
            line(description.effects, t.danger());
            paint_prompt(p);
            return;
        }
        line(description.transaction, t.text_primary());
        auto partition = [&](const char *name, const char *id) {
            std::string device;
            for (int i = 0; *id && i < view.count; ++i) {
                const auto &part = view.devices[i];
                if (part.disk == view.selected && !strcmp(part.partuuid, id))
                    device = std::string("/dev/") + part.name + "    " + capacity(part.size) + "    ";
            }
            line(std::string(name) + "    " + device + (*id ? std::string("PARTUUID=") + id : "not identified"), t.text_secondary());
        };
        partition("ESP", r.esp_id);
        partition("Root", r.root_id);
        if (r.root_id[0] && !r.home_id[0] && !progress.plan.home_end)
            line("/home    On the root partition", t.text_secondary());
        else partition("/home", r.home_id);
        if (!progress.success) line(progress.message, t.warning());
        else if (repaired_esp && r.state == RECOVERY_PENDING)
            line("ESP repair verified. Confirm cleanup separately to finish installation.", t.success());
        else if (repaired_esp && (r.state == RECOVERY_FRESH || r.state == RECOVERY_FRESH_COMMIT))
            line("ESP repair verified. Confirm the next installation step separately.", t.success());
        else if (automatic_inspection) line("These results are from a new disk inspection.", t.warning());
        line(description.effects, confirming() ? t.danger() : verified_disk() ? t.success() : t.warning());
        if (confirming()) paint_prompt(p);
    }

    void paint_review(Painter &p) const {
        auto &t = current_theme();
        if (reinstalling()) title(p, finalizing ? "System committed: finish cleanup" :
            progress.prepared.action == REINSTALL_RESUME ? "Resume interrupted reinstall" : "Reinstall SzpontOS",
            path + "   /   Keep GPT and /home " + progress.prepared.home + "   /   " + progress.prepared.home_partuuid);
        else if (existing()) title(p, "Napraw SzpontOS", std::string(progress.binding.profile == PROFILE_DESKTOP ? "Desktop" : "CLI") +
                             "   /   " + progress.root_path + "   /   PARTUUID=" + progress.partuuid);
        else title(p, "Review installation", username->text() + "@" + config.hostname + "    /    " + target_summary());
        Rect map{body.x, body.y + ui_px(70), body.width, ui_px(compact() ? 116 : 147)};
        p.fill_rounded_rect(map, ui_px(12), t.control_bg());
        int left = map.x + ui_px(18), w = map.width - ui_px(36);
        label(p, {left, map.y + ui_px(7), w, ui_px(24)}, reinstalling() ? "Preserved accounts (UID:GID), passwords and groups" : existing() ? "Restore BOOTX64.EFI, kernel, initramfs and limine.conf" : std::string(config.language) + "   /   XKB: " +
              config.keyboard + "   /   " + config.timezone, t.default_font().with_weight(FontWeight::Bold), t.text_primary());
        label(p, {left, map.y + ui_px(7), w, ui_px(24)}, "UEFI   /   Limine", t.caption_font(), t.text_secondary(), TextAlignment::Right);
        if (!reinstalling()) partition_map(p, {left, map.y + ui_px(compact() ? 24 : 37), w, ui_px(74)}, progress.plan);
        label(p, {left, map.bottom() - ui_px(compact() ? 20 : 30), w, ui_px(20)}, progress.preview.ranges,
              t.mono_font().with_size(ui_px(11)), t.text_secondary());

        int y = confirmation->pos().y - ui_px(compact() ? 105 : 126);
        std::string warning = "All data on " + path + " will be erased.";
        if (finalizing) warning = "Clear only the recovery record on " + path + ". Keep GPT, ESP, root and /home.";
        else if (reinstalling()) warning = std::string("Erase root ") + progress.root_path + " and rebuild ESP on " + path + ". Keep /home read-only.";
        else if (existing()) warning = "Replace only the 512 MiB ESP on " + path + ". Keep GPT, root and /home.";
        else if (children_count) warning += " Partitions to remove: " + std::to_string(children_count) + ".";
        Rect alert{body.x, y, body.width, ui_px(52)};
        p.fill_rounded_rect(alert, ui_px(10), Color::lerp(t.surface(), t.danger(), .1f));
        draw_symbol(p, Symbol::Info, {body.x + ui_px(16), y + ui_px(15), ui_px(22), ui_px(22)}, t.danger());
        label(p, {body.x + ui_px(48), y, body.width - ui_px(60), alert.height}, warning,
              t.default_font().with_weight(FontWeight::Bold), t.danger());
        paint_prompt(p);
    }

    void paint_prompt(Painter &p) const {
        auto &t = current_theme();
        Rect prompt{body.x, confirmation->pos().y - ui_px(33), body.width, ui_px(26)};
        label(p, prompt, "Type " + path + " to confirm the target disk", t.default_font(), t.text_primary());
        const auto &value = confirmation->text();
        if (value == path || path.compare(0, value.size(), value) != 0)
            label(p, prompt, value == path ? "Disk path matches" : "Path does not match",
                  t.caption_font(), value == path ? t.success() : t.danger(), TextAlignment::Right);
    }

    static int phase(install_stage_t stage) {
        switch (stage) {
        case STAGE_GPT: case STAGE_FAT32: case STAGE_EXT2: return 1;
        case STAGE_ESP: case STAGE_PUBLISH: case STAGE_CLOSE: case STAGE_RESOLVE: return 2;
        case STAGE_COPY: case STAGE_SYNC_SYSTEM: return 3;
        case STAGE_VERIFY: return 4;
        case STAGE_COMMIT: case STAGE_SYNC_COMMIT: case STAGE_VERIFY_COMMIT: case STAGE_CLEANUP: return 5;
        default: return 0;
        }
    }

    void paint_progress(Painter &p) const {
        auto &t = current_theme();
        bool writing = page == Installing;
        if (recovering()) title(p, writing ? "Recovering SzpontOS" : "Inspecting installation (read only)", target_summary());
        else title(p, writing ? (finalizing ? "Finalizing reinstallation" : reinstalling() ? "Reinstalling SzpontOS" : existing() ? "Repairing UEFI boot" : "Installing SzpontOS") : "Checking your setup", target_summary());
        int cy = body.y + body.height / 2;
        Rect card{body.x, cy - ui_px(86), body.width, ui_px(160)};
        p.fill_rounded_rect(card, ui_px(14), t.control_bg());
        int x = card.x + ui_px(24), w = card.width - ui_px(48);
        int64_t elapsed = std::max<int64_t>(0, install_monotonic_ms() - started);
        char clock[40];
        snprintf(clock, sizeof(clock), "%02lu:%02lu", (unsigned long)(elapsed / 60000), (unsigned long)(elapsed / 1000 % 60));
        Rect stage{x, cy - ui_px(61), w, ui_px(30)};
        label(p, stage, progress.message[0] ? progress.message : "Starting...", t.title_font(), t.text_primary());
        label(p, stage, clock, t.mono_font(), t.text_secondary(), TextAlignment::Right);
        Rect track{x, cy - ui_px(10), w, ui_px(10)};
        p.fill_rounded_rect(track, ui_px(5), t.control_border());
        Rect info{x, cy + ui_px(17), w, ui_px(26)};
        if (progress.total) {
            unsigned done = std::min(progress.done, progress.total);
            int filled = int(uint64_t(w) * done / progress.total);
            if (filled) p.fill_rounded_rect({x, track.y, filled, track.height}, ui_px(5), t.accent());
            label(p, info, progress.outcome, t.default_font(), t.text_secondary());
            label(p, info, std::to_string(uint64_t(done) * 100 / progress.total) + "%",
                  t.default_font(), t.accent(), TextAlignment::Right);
        } else {
            int position = int(elapsed / 160 % 20);
            int offset = (position > 10 ? 20 - position : position) * (w - w / 4) / 10;
            p.fill_rounded_rect({x + offset, track.y, w / 4, track.height}, ui_px(5), t.accent());
            label(p, info, writing ? "Keep the computer powered on until verification finishes." :
                  "Checking the disk, system files and boot loader. No disk changes yet.", t.default_font(), t.text_secondary());
        }
        if (writing && !existing()) {
            const char *names[] = {"Prepare", "Format", "UEFI", "Copy", "Verify", "Finalize"};
            int current = phase(progress.stage);
            for (int i = 0; i < 6; ++i) {
                int col = body.x + body.width * i / 6, y = card.bottom() + ui_px(30);
                marker(p, {col, y, ui_px(24), ui_px(24)}, i + 1, current == i, i < current);
                label(p, {col + ui_px(30), y, body.width / 6 - ui_px(30), ui_px(24)}, names[i],
                      t.default_font(), current == i ? t.accent() : t.text_secondary());
            }
        }
    }

    void paint_result(Painter &p) const {
        auto &t = current_theme();
        bool ok = progress.success;
        Color accent = ok ? t.success() : t.warning();
        int cy = body.y + body.height / 2;
        int center = body.x + body.width / 2;
        Rect icon{center - ui_px(36), cy - ui_px(153), ui_px(72), ui_px(72)};
        p.fill_rounded_rect(icon, ui_px(36), Color::lerp(t.surface(), accent, .14f));
        draw_symbol(p, ok ? Symbol::Check : Symbol::Info, icon.shrunk_by(Insets(ui_px(15))), accent);
        auto line = [&](int dy, std::string text, Font font, Color color) {
            label(p, {body.x, cy + (dy < 0 ? -ui_px(-dy) : ui_px(dy)), body.width, ui_px(30)},
                  text, font, color, TextAlignment::Center);
        };
        line(-60, page == Unavailable ? "Start from the live ISO" : recovering() ? progress.message : progress.committed_pending ? "System committed, check disk" :
             finalizing ? (ok ? "Cleanup verified" : "Cleanup not verified") : existing() && !reinstalling() ? (ok ? "UEFI repair verified" : "UEFI repair failed") : ok ? "Installation verified" : "Installation not verified",
             t.title_font().with_size(ui_px(25)), t.text_primary());
        if (page == Unavailable) {
            line(0, status, t.default_font(), t.text_primary());
            line(32, advice, t.default_font(), t.text_secondary());
        } else if (ok) {
            line(-12, target_summary(), t.default_font(), t.text_primary());
            line(18, std::string(progress.root_path) + "   /   Ext2   /   PARTUUID=" + progress.partuuid, t.mono_font(), t.text_secondary());
            line(65, existing() ? "Remove the ISO and restart to boot from disk." : "Power off, remove the installation media, then boot from the disk in UEFI mode.", t.default_font(), t.text_primary());
            line(107, progress.outcome, t.caption_font(), t.success());
        } else {
            line(-10, progress.message, t.default_font(), t.warning());
            line(22, progress.outcome, t.default_font(), t.text_primary());
            line(64, progress.committed_pending ? (reinstalling() ? "Recheck with the same ISO. Only clear the recovery record." :
                 "Inspect the installation from the same ISO before booting.") :
                 "Check the installation log and the disk before trying again.", t.default_font(), t.text_secondary());
            line(100, reinstalling() ? "szpontinstall --reinstall --disk " + path + " --keep-home" :
                 "szpontinstall --inspect --disk " + path, t.mono_font(), t.text_secondary());
        }
    }

public:
    InstallerWindow(Size size, bool full) : Window(size, "SzpontOS Installer"), fullscreen(full) {
        set_app_id("szpontinstall-gui");
        auto &backend = X11Backend::instance();
        auto screen = backend.screen_size();
        if (fullscreen) set_override_redirect(true);
        else backend.set_window_size_hints(backend_handle(), {0, 0}, {1, 1}, {ui_px(720), ui_px(500)});
        set_position({(screen.width - width()) / 2, (screen.height - height()) / 2});
        const char *const *options[] = {install_languages, install_keyboards};
        const char *descriptions[][3] = {{"System default", "English (United States)", "Polski"},
                                         {"English (US)", "Polish (programmer)"}};
        for (int i = 0; i < 3; ++i) {
            choices[i] = std::make_shared<ListBox>();
            std::vector<ListEntry> rows;
            if (i == Zone - Language) {
                size_t count;
                zone_record_t *catalog = zone_catalog_load("", &count);
                if (catalog) zones.emplace_back("UTC");
                for (size_t j = 0; j < count; ++j)
                    if (strcmp(catalog[j].name, "UTC")) zones.emplace_back(catalog[j].name);
                free(catalog);
                filter_zones({});
            } else {
                for (int j = 0; options[i][j]; ++j) rows.push_back({options[i][j], descriptions[i][j], {}});
                choices[i]->set_entries(std::move(rows));
                choices[i]->set_selected(0);
            }
            add_child(choices[i]);
        }
        add_child(zone_search);
        zone_search->set_placeholder("Search by region or city");
        zone_search->on_text_changed.connect([this](const std::string &query) { filter_zones(query); });
        zone_search->on_return_pressed.connect([this](const std::string &) { advance(); });
        hostname->set_text(config.hostname);
        hostname->on_return_pressed.connect([this](const std::string &) { advance(); });
        for (auto &w : std::vector<std::shared_ptr<Widget>>{hostname, disks, partitions, profiles, replace, refresh, root_size, separate_home,
                                                           full_name, username, password, repeat,
                                                            confirmation, review, repair, reinstall, recover, kept_accounts, install, back, power}) add_child(w);
        root_size->set_placeholder("Root: 8192 MiB");
        root_size->on_text_changed.connect([this](const std::string &) { notice(); });
        separate_home->on_toggled.connect([this](bool) { notice(); });
        full_name->set_placeholder("Full name");
        username->set_placeholder("Username");
        password->set_placeholder("Password (10-126 bytes)");
        repeat->set_placeholder("Confirm password");
        password->set_password(true);
        repeat->set_password(true);
        full_name->on_return_pressed.connect([this](const std::string &) { username->set_focus(); });
        username->on_return_pressed.connect([this](const std::string &) { password->set_focus(); });
        password->on_return_pressed.connect([this](const std::string &) { repeat->set_focus(); });
        repeat->on_return_pressed.connect([this](const std::string &) { prepare_account(); });
        disks->on_selected.connect([this](int i) { select_disk(i); });
        profiles->changed.connect([this] { if (view.selected) notice(); });
        replace->on_toggled.connect([this](bool) { notice(); });
        review->set_style(ButtonStyle::Primary);
        install->set_style(ButtonStyle::Danger);
        power->set_style(ButtonStyle::Primary);
        power->set_symbol(Symbol::Power);
        confirmation->set_placeholder("Full disk path");
        confirmation->on_text_changed.connect([this](const std::string &value) {
            install->set_enabled(confirming() && value == path);
            update(body);
        });
        confirmation->on_return_pressed.connect([this](const std::string &) { confirm(); });
        refresh->on_click.connect([this] {
            if (page == Recovery) reinspect();
            else if (page == Select) reload();
        });
        review->on_click.connect([this] { advance(); });
        repair->on_click.connect([this] {
            if (page != Welcome) return;
            view.mode = GUI_REPAIR;
            reload(true);
        });
        reinstall->on_click.connect([this] {
            if (page != Welcome) return;
            view.mode = GUI_REINSTALL;
            reload(true);
        });
        recover->on_click.connect([this] {
            if (page != Welcome) return;
            view.mode = GUI_RECOVER;
            reload(true);
        });
        install->on_click.connect([this] { confirm(); });
        back->on_click.connect([this] { go_back(); });
        power->on_click.connect([this] {
            if (verified_disk() || ((fullscreen || existing()) && page == Finished && progress.success)) {
                power_requested = true;
                close();
            }
        });
        // The greeter is hidden while this window is open. Keep progress on
        // screen during writes instead of leaving a blank display on Esc.
        set_close_guard([this] { return !fullscreen || page != Installing; });
        on_close.connect([this] {
            fprintf(stderr, "GUI closed%s\n", page == Installing ? "; installation continues" : "");
        });
        refresh_style();
        if (geteuid() || access("/szpontinstall/inventory", R_OK)) {
            notice("Installation runs from the SzpontOS live system with administrator privileges.",
                   "On the live sign-in screen, choose Install SzpontOS (F8) before signing in.");
            show_page(Unavailable);
        } else {
            reload(true);
            show_page(Welcome);
        }
    }

    int run() {
        auto *data = static_cast<X11WindowData *>(backend_handle());
        if (!data) return 1;
        X11Backend::instance().set_raw_event_filter([this, data](const void *event) {
            return !is_visible() || install_gui_filter(event, data->x_win, path.c_str());
        });
        show();
        auto *app = Application::instance();
        auto tick = app->set_interval(160, [this] {
            if (working() && install_gui_fd(controller) < 0) return receive(-1);
            if (working()) update({body.x, body.y + body.height / 2 - ui_px(64), body.width, ui_px(112)});
        });
        app->exec();
        app->cancel_timer(tick);
        X11Backend::instance().set_raw_event_filter({});
        int fd = install_gui_fd(controller);
        if (fd >= 0) app->unwatch_fd(fd);
        if (!install_gui_finish(controller) && !verified_disk()) return 1;
        if (existing() && power_requested) return kill(1, SIGINT) ? 1 : 0;
        return power_requested ? INSTALL_SESSION_POWER_OFF : 0;
    }

    ~InstallerWindow() override { free(view.devices); }

    void on_resize(ResizeEvent &event) override {
        Window::on_resize(event);
        int w = fullscreen ? std::min(width(), ui_px(924)) : width();
        int h = fullscreen ? std::min(height(), ui_px(612)) : height();
        panel = {(width() - w) / 2, (height() - h) / 2, w, h};
        if (fullscreen && (!wallpaper || wallpaper->size() != size())) {
            wallpaper = load_artwork(default_wallpaper(), size(), true);
            if (wallpaper) Painter(*wallpaper).fill_rect(wallpaper->rect(), Color(4, 12, 18, 115));
        }
        int pad = ui_px(compact() ? 20 : 32), gap = ui_px(14);
        body = panel.shrunk_by({ui_px(compact() ? 66 : 94), pad, ui_px(compact() ? 72 : 90), pad});
        int half = (body.width - gap) / 2;
        int y = body.y + ui_px(compact() ? 89 : 102);
        int row = 0;
        for (auto &field : {full_name, username, password, repeat}) {
            field->set_bounds({body.x, y + row * ui_px(54), body.width, ui_px(42)});
            ++row;
        }
        int tile_height = ui_px(compact() ? 60 : 76);
        int tile_y = body.bottom() - ui_px(66);
        int list_h = tile_y - ui_px(38) - y;
        disks->set_bounds({body.x, y, half, list_h});
        partition_area = {body.x + half + gap, y, half, list_h};
        partitions->set_bounds(partition_area);
        profiles->set_bounds({body.x, y, body.width, tile_height});
        hostname->set_bounds({body.x, y, body.width, ui_px(42)});
        for (auto &list : choices) list->set_bounds({body.x, y, body.width, list_h});
        zone_search->set_bounds({body.x, y, body.width, ui_px(36)});
        choices[Zone - Language]->set_bounds({body.x, y + ui_px(42), body.width, list_h});
        replace->set_bounds({body.right() - ui_px(230), tile_y - ui_px(34), ui_px(230), ui_px(30)});
        refresh->set_bounds({body.right() - ui_px(130), body.y + ui_px(2), ui_px(130), ui_px(34)});
        confirmation->set_bounds({body.x, body.bottom() - ui_px(46), body.width, ui_px(42)});
        int bar_y = body.bottom() + ui_px(compact() ? 22 : 30);
        Rect action{body.right() - ui_px(194), bar_y, ui_px(194), ui_px(40)};
        for (auto &b : {review, install, power}) b->set_bounds(action);
        repair->set_bounds({body.x + ui_px(96), body.y + ui_px(188), ui_px(205), action.height});
        reinstall->set_bounds({body.x + ui_px(315), body.y + ui_px(188), ui_px(220), action.height});
        recover->set_bounds({body.x + ui_px(96), body.y + ui_px(240), ui_px(205), action.height});
        kept_accounts->set_bounds({body.x + ui_px(18), body.y + ui_px(103), body.width - ui_px(36), ui_px(compact() ? 60 : 82)});
        back->set_bounds({body.x, bar_y, ui_px(112), action.height});
        root_size->set_bounds({body.x + ui_px(126), bar_y, ui_px(155), action.height});
        separate_home->set_bounds({body.x + ui_px(292), bar_y, action.x - body.x - ui_px(296), action.height});
    }

    void on_paint(Painter &p) override {
        auto &t = current_theme();
        if (body.intersected(p.current_clip()) == p.current_clip()) {
            p.fill_rect(body, t.surface());
        } else {
            Window::on_paint(p);
            if (wallpaper) p.draw_bitmap({0, 0}, *wallpaper);
            if (fullscreen) p.draw_shadow(panel, 14, Color(0, 0, 0, 130));
            p.fill_rounded_rect(panel, fullscreen ? ui_px(20) : 0, t.surface());
            if (fullscreen) p.draw_rounded_rect(panel, ui_px(20), t.surface_border());
        }
        header(p);
        if (page < Select) {
            static const char *titles[] = {"Welcome to SzpontOS", "System language", "Keyboard layout", "Time zone",
                                           "Computer name", "Installation profile"};
            static const char *hints[] = {"Set up your system, choose a disk and create an administrator account.",
                "Choose the default language for applications and the shell.", "Choose the keyboard layout for Xorg and sign-in.",
                "The hardware clock stays in UTC.", "Use letters, digits and internal hyphens (up to 63 characters).",
                "Choose the graphical desktop or a command-line system."};
            title(p, titles[page], hints[page]);
            if (page == Welcome) {
                p.draw_bitmap({body.x, body.y + ui_px(100)}, app_icon("szpont", "szpont", ui_px(76)));
                label(p, {body.x + ui_px(96), body.y + ui_px(110), body.width - ui_px(96), ui_px(48)},
                      "You can review all settings before erasing the target disk.", t.default_font(), t.text_primary());
            }
            if (!status.empty()) label(p, {body.x, body.bottom() - ui_px(40), body.width, ui_px(32)}, status, t.default_font(), t.warning());
        }
        else if (page == Select) paint_selection(p);
        else if (page == Account) {
            title(p, "Create your administrator account", "Username: start with a lowercase letter, then a-z, 0-9, _ or - (32 max).");
            label(p, {body.x, body.bottom() - ui_px(36), body.width, ui_px(32)},
                  !status.empty() ? status : saved_account.hash[0] ? "Leave both password fields blank to keep the password for this account." :
                  "Use your password to sign in and authorize commands with sudo.",
                  t.default_font(), status.empty() ? t.text_secondary() : t.warning());
        }
        else if (page == Confirm) paint_review(p);
        else if (page == Recovery) paint_recovery(p);
        else if (working()) paint_progress(p);
        else paint_result(p);
        Rect footer{body.x, back->pos().y, body.width, back->height()};
        std::string hint = page < Select ? "Setup   /   " + std::to_string(page + 1) + " of 6" :
                           confirming() ? "Changes cannot be undone." :
                           page == Installing ? "Do not power off" :
                           page == Finished ? "Log: " INSTALL_GUI_LOG : "";
        label(p, footer, hint, t.caption_font(), page == Confirm ? t.warning() : t.text_secondary(), TextAlignment::Center);
    }

    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) go_back();
        else if (page == Select && event.keysym() == XK_F5) reload();
        else if (page == Recovery && event.keysym() == XK_F5) reinspect();
        else if (page <= Select && (event.keysym() == XK_Return || event.keysym() == XK_KP_Enter)) advance();
        else Window::on_key_down(event);
    }
};

int main(int argc, char **argv) {
    if (!getenv("DISPLAY")) setenv("DISPLAY", ":0", 1);
    bool fullscreen = argc == 3 && !strcmp(argv[1], "--fullscreen");
    Application app(argc, argv, false);
    auto &backend = X11Backend::instance();
    if (!backend.display()) return 1;
    if (fullscreen) ThemeManager::instance().select(argv[2], 100, true);
    auto size = backend.screen_size();
    if (!fullscreen) size = {std::min(size.width, ui_px(924)), std::min(size.height, ui_px(612))};
    auto window = std::make_shared<InstallerWindow>(size, fullscreen);
    return window->run();
}
