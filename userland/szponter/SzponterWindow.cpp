#include "SzponterWindow.hpp"
#include "Config.hpp"
#include "XdgApp.hpp"
#include "FileOperations.hpp"
#include <X11/keysym.h>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 0x00000001U
#endif
extern "C" int renameat2(const char *, const char *, unsigned);

namespace Szponter {
using namespace SzpontUI;

namespace {

std::string lower(std::string text) {
    for (auto &character : text) character = static_cast<char>(tolower(static_cast<unsigned char>(character)));
    return text;
}

std::string trim(const std::string &text) {
    size_t start = text.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(start, end - start + 1);
}

std::string normalize_path(std::string path) {
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    return path.empty() ? std::string{"/"} : path;
}

std::string unquote_value(std::string val) {
    val = trim(val);
    if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') ||
                            (val.front() == '\'' && val.back() == '\''))) {
        val = val.substr(1, val.size() - 2);
    }
    return val;
}

bool mkdir_p(const std::string &path, mode_t mode = 0755) {
    if (path.empty() || path == "/") return true;
    std::string cur;
    size_t pos = 0;
    if (path.front() == '/') {
        cur = "/";
        pos = 1;
    }
    while (pos <= path.size()) {
        size_t slash = path.find('/', pos);
        std::string part = slash == std::string::npos ? path.substr(pos) : path.substr(pos, slash - pos);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/') cur += '/';
            cur += part;
            struct stat st {};
            if (stat(cur.c_str(), &st) != 0) {
                if (mkdir(cur.c_str(), mode) != 0 && errno != EEXIST) return false;
            } else if (!S_ISDIR(st.st_mode)) {
                return false;
            }
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    return true;
}

FileType file_type(const std::string &name, mode_t mode) {
    if (S_ISDIR(mode)) return FileType::Directory;
    if (!S_ISREG(mode)) return FileType::Other;
    if (name.size() >= 8 && lower(name.substr(name.size() - 8)) == ".desktop") return FileType::DesktopApp;
    auto mime = SzpontDesktop::XdgRegistry::document_type(name);
    if (mime == "text/plain") return FileType::Text;
    if (!mime.empty()) return FileType::Image;
    if (mode & (S_IXUSR | S_IXGRP | S_IXOTH)) return FileType::Executable;
    return FileType::Other;
}

std::string document_mime(const FileItem &item) {
    if (item.broken_symlink || !S_ISREG(item.mode) || item.type == FileType::Executable ||
        item.type == FileType::DesktopApp) return {};
    return SzpontDesktop::XdgRegistry::document_type(item.name, item.full_path);
}

std::string file_size(size_t bytes) {
    char text[32]{};
    if (bytes < 1024) snprintf(text, sizeof(text), "%zu B", bytes);
    else if (bytes < 1024 * 1024) snprintf(text, sizeof(text), "%.1f KiB", bytes / 1024.0);
    else snprintf(text, sizeof(text), "%.1f MiB", bytes / (1024.0 * 1024.0));
    return text;
}

bool remove_path(const std::string &path, bool is_symlink, std::string &err_out) {
    if (path.empty() || path == "/") {
        err_out = "Refusing to remove root filesystem.";
        return false;
    }
    if (is_symlink) {
        if (unlink(path.c_str()) != 0) {
            err_out = strerror(errno);
            return false;
        }
        return true;
    }
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0) {
        err_out = strerror(errno);
        return false;
    }
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
        if (unlink(path.c_str()) != 0) {
            err_out = strerror(errno);
            return false;
        }
        return true;
    }
    DIR *dir = opendir(path.c_str());
    if (!dir) {
        err_out = strerror(errno);
        return false;
    }
    bool ok = true;
    while (auto *ent = readdir(dir)) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        std::string child = path + "/" + ent->d_name;
        struct stat cst {};
        if (lstat(child.c_str(), &cst) != 0) {
            err_out = strerror(errno);
            ok = false;
            break;
        }
        if (!remove_path(child, S_ISLNK(cst.st_mode), err_out)) {
            ok = false;
            break;
        }
    }
    closedir(dir);
    if (!ok) return false;
    if (rmdir(path.c_str()) != 0) {
        err_out = strerror(errno);
        return false;
    }
    return true;
}

std::string resolve_xdg_value(const std::string &raw, const std::string &home) {
    std::string val = unquote_value(raw);
    if (val.empty()) return {};
    if (val == "$HOME" || val == "${HOME}" || val == "~") return home;
    std::string base = home == "/" ? std::string{} : home;
    if (val.rfind("$HOME/", 0) == 0) return base + "/" + val.substr(6);
    if (val.rfind("${HOME}/", 0) == 0) return base + "/" + val.substr(8);
    if (val.rfind("~/", 0) == 0) return base + "/" + val.substr(2);
    if (val.front() == '/') return normalize_path(val);
    return normalize_path(base + "/" + val);
}

} // namespace

class AppChooser final : public Widget {
public:
    AppChooser() : Widget("AppChooser") {
        add_child(programs);
        add_child(remember);
        add_child(cancel);
        add_child(open);
        open->set_style(ButtonStyle::Primary);
        set_visible(false);
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int w = std::min(width() - ui_px(24), ui_px(460));
        int h = std::min(height(), ui_px(320));
        card = {(width() - w) / 2, (height() - h) / 2, w, h};
        int pad = ui_px(16), x = card.x + pad, row = ThemeManager::instance().control_height();
        int y = card.bottom() - pad - row, half = (w - 3 * pad) / 2;
        cancel->set_bounds({x, y, half, row});
        open->set_bounds({x + half + pad, y, half, row});
        y -= row + ui_px(8);
        remember->set_bounds({x, y, w - 2 * pad, row});
        programs->set_bounds({x, card.y + ui_px(52), w - 2 * pad, std::max(row, y - card.y - ui_px(60))});
    }

    void on_paint(Painter &painter) override {
        auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, Color(0, 0, 0, 112));
        painter.fill_rounded_rect(card, theme.corner_radius_card(), theme.surface());
        painter.draw_text({card.x + ui_px(16), card.y + ui_px(8), card.width - ui_px(32), ui_px(36)},
                          "Open with: " + item.name, theme.title_font(), theme.text_primary());
    }

    Rect card;
    FileItem item;
    std::string mime;
    std::vector<SzpontDesktop::XdgApp> apps;
    std::shared_ptr<ListBox> programs{std::make_shared<ListBox>()};
    std::shared_ptr<Switch> remember{std::make_shared<Switch>()};
    std::shared_ptr<Button> cancel{std::make_shared<Button>("Cancel")};
    std::shared_ptr<Button> open{std::make_shared<Button>("Open")};
};

SzponterWindow::SzponterWindow(int w, int h, const std::string &initial_path)
    : Window({ui_px(w), ui_px(h)}, "Szponter") {
    set_app_id("szponter");
    chooser_ = std::make_shared<AppChooser>();
    for (auto &widget : std::vector<std::shared_ptr<Widget>>{
             back_, forward_, up_, home_btn_, refresh_, new_folder_btn_, terminal_btn_,
             hidden_btn_, mode_, rename_btn_, copy_btn_, cut_btn_, paste_btn_, path_, search_, new_folder_name_, create_folder_btn_,
             cancel_folder_btn_, open_with_btn_, places_, list_, dialog_, chooser_}) {
        add_child(widget);
    }

    create_folder_btn_->set_style(ButtonStyle::Primary);
    new_folder_name_->set_placeholder("New folder name");
    new_folder_name_->set_visible(false);
    create_folder_btn_->set_visible(false);
    cancel_folder_btn_->set_visible(false);

    setup_xdg_places();

    places_->on_activated.connect([this](int index) {
        if (index < 0 || static_cast<size_t>(index) >= shortcuts_.size()) return;
        if (shortcuts_[index].path != current_path_) navigate_to(shortcuts_[index].path);
        list_->set_focus();
    });
    places_->on_selected.connect([this](int index) {
        if (index < 0 || static_cast<size_t>(index) >= shortcuts_.size()) return;
        if (shortcuts_[index].path != current_path_) navigate_to(shortcuts_[index].path);
    });

    list_->set_grid(true);
    list_->on_selected.connect([this](int) {
        if (!error_.empty()) error_.clear();
        update(status_);
    });
    list_->on_activated.connect([this](int index) {
        if (index >= 0 && static_cast<size_t>(index) < visible_.size()) {
            auto item = files_[visible_[index]];
            open_item(item);
        }
    });

    path_->set_placeholder("Folder path (supports ~)");
    path_->on_return_pressed.connect([this](const std::string &folder) { navigate_to(folder); });
    search_->set_placeholder("Filter files");
    search_->on_text_changed.connect([this](const std::string &) { update_filter(); });

    back_->on_click.connect([this]() { visit(-1); });
    forward_->on_click.connect([this]() { visit(1); });
    up_->on_click.connect([this]() { go_up(); });
    home_btn_->on_click.connect([this]() { navigate_to(home_dir_); });
    refresh_->on_click.connect([this]() { load_directory(current_path_, true); });
    new_folder_btn_->on_click.connect([this]() { toggle_new_folder(!creating_folder_); });
    terminal_btn_->on_click.connect([this]() { open_terminal(); });
    hidden_btn_->on_click.connect([this]() { toggle_hidden(); });
    mode_->on_click.connect([this]() {
        grid_ = !grid_;
        list_->set_grid(grid_);
        mode_->set_text(grid_ ? "List view" : "Grid view");
    });
    rename_btn_->on_click.connect([this]() { FileItem item; if (selected_item(item)) begin_name_edit(&item); });
    copy_btn_->on_click.connect([this]() { copy_selected(false); });
    cut_btn_->on_click.connect([this]() { copy_selected(true); });
    paste_btn_->on_click.connect([this]() { paste_clipboard(); });
    open_with_btn_->on_click.connect([this]() { open_with(); });
    chooser_->cancel->on_click.connect([this]() {
        chooser_->set_visible(false);
        set_focus_scope(nullptr);
        list_->set_focus();
        update();
    });
    chooser_->programs->on_activated.connect([this](int) { chooser_->open->on_click(); });
    chooser_->open->on_click.connect([this]() {
        auto &choice = *chooser_;
        int index = choice.programs->selected();
        if (index < 0 || static_cast<size_t>(index) >= choice.apps.size()) return;
        const auto &app = choice.apps[index];
        choice.cancel->on_click();
        if (app.launch(SzpontDesktop::DesktopConfig::load().terminal, choice.item.full_path, current_path_) < 0)
            error_ = "Could not start " + app.name + ": " + strerror(errno);
        else if (choice.remember->is_checked() && !SzpontDesktop::XdgRegistry::set_default(choice.mime, app.id))
            error_ = std::string("Could not save default: ") + strerror(errno);
        update(status_);
    });

    new_folder_name_->on_return_pressed.connect([this](const std::string &) { finish_name_edit(); });
    create_folder_btn_->on_click.connect([this]() { create_folder(); });
    cancel_folder_btn_->on_click.connect([this]() { toggle_new_folder(false); });
    dialog_->on_dismissed.connect([this]() { list_->set_focus(); });

    signal(SIGCHLD, SIG_IGN);
    navigate_to(initial_path.empty() ? home_dir_ : initial_path);
    if (current_path_.empty()) navigate_to(home_dir_);
    if (current_path_.empty()) navigate_to("/");
    refresh_style();
}

void SzponterWindow::setup_xdg_places() {
    const char *env_home = getenv("HOME");
    if (env_home && env_home[0] == '/') {
        home_dir_ = normalize_path(env_home);
    } else if (struct passwd *pw = getpwuid(getuid()); pw && pw->pw_dir && pw->pw_dir[0] == '/') {
        home_dir_ = normalize_path(pw->pw_dir);
    } else {
        home_dir_ = "/";
    }

    struct XdgSpec {
        const char *default_key;
        const char *user_key;
        const char *label;
        std::string rel_default;
    };
    std::vector<XdgSpec> specs = {
        {"DESKTOP", "XDG_DESKTOP_DIR", "Desktop", "Desktop"},
        {"DOCUMENTS", "XDG_DOCUMENTS_DIR", "Documents", "Documents"},
        {"DOWNLOAD", "XDG_DOWNLOAD_DIR", "Downloads", "Downloads"},
        {"MUSIC", "XDG_MUSIC_DIR", "Music", "Music"},
        {"PICTURES", "XDG_PICTURES_DIR", "Pictures", "Pictures"},
        {"VIDEOS", "XDG_VIDEOS_DIR", "Videos", "Videos"},
    };

    if (FILE *def = fopen("/etc/xdg/user-dirs.defaults", "r")) {
        char line[512];
        while (fgets(line, sizeof(line), def)) {
            std::string row = trim(line);
            if (row.empty() || row.front() == '#') continue;
            size_t eq = row.find('=');
            if (eq == std::string::npos) continue;
            std::string k = trim(row.substr(0, eq));
            std::string v = unquote_value(row.substr(eq + 1));
            if (v.empty()) continue;
            for (auto &s : specs) {
                if (k == s.default_key) s.rel_default = v;
            }
        }
        fclose(def);
    }

    std::vector<std::string> resolved(specs.size());
    for (size_t i = 0; i < specs.size(); ++i) {
        resolved[i] = resolve_xdg_value(specs[i].rel_default, home_dir_);
    }

    const char *xdg_cfg_env = getenv("XDG_CONFIG_HOME");
    std::string config_dir = (xdg_cfg_env && xdg_cfg_env[0] == '/')
        ? normalize_path(xdg_cfg_env)
        : (home_dir_ == "/" ? std::string{"/.config"} : home_dir_ + "/.config");
    std::string user_dirs_file = config_dir + "/user-dirs.dirs";

    bool has_user_dirs = false;
    if (FILE *uf = fopen(user_dirs_file.c_str(), "r")) {
        has_user_dirs = true;
        char line[512];
        while (fgets(line, sizeof(line), uf)) {
            std::string row = trim(line);
            if (row.empty() || row.front() == '#') continue;
            size_t eq = row.find('=');
            if (eq == std::string::npos) continue;
            std::string k = trim(row.substr(0, eq));
            std::string v = resolve_xdg_value(row.substr(eq + 1), home_dir_);
            if (v.empty()) continue;
            for (size_t i = 0; i < specs.size(); ++i) {
                if (k == specs[i].user_key) resolved[i] = v;
            }
        }
        fclose(uf);
    }

    if (home_dir_ != "/" && access(home_dir_.c_str(), W_OK) == 0) {
        for (size_t i = 0; i < specs.size(); ++i) {
            if (!resolved[i].empty() && resolved[i].rfind(home_dir_ + "/", 0) == 0) {
                mkdir_p(resolved[i], 0755);
            }
        }
        if (!has_user_dirs && mkdir_p(config_dir, 0755)) {
            if (FILE *wf = fopen(user_dirs_file.c_str(), "w")) {
                fprintf(wf, "# XDG user directories configuration\n");
                for (size_t i = 0; i < specs.size(); ++i) {
                    const std::string &p = resolved[i];
                    if (p.rfind(home_dir_ + "/", 0) == 0) {
                        fprintf(wf, "%s=\"$HOME/%s\"\n", specs[i].user_key,
                                p.substr(home_dir_.size() + 1).c_str());
                    } else {
                        fprintf(wf, "%s=\"%s\"\n", specs[i].user_key, p.c_str());
                    }
                }
                fclose(wf);
            }
        }
    }

    shortcuts_.clear();
    shortcuts_.push_back({"Home", home_dir_, ":folder"});
    for (size_t i = 0; i < specs.size(); ++i) {
        if (!resolved[i].empty()) shortcuts_.push_back({specs[i].label, resolved[i], ":folder"});
    }
    if (home_dir_ != "/") {
        shortcuts_.push_back({"Filesystem", "/", ":folder"});
    }

    std::vector<ListEntry> place_entries;
    place_entries.reserve(shortcuts_.size());
    for (const auto &item : shortcuts_) {
        place_entries.push_back({item.label, {}, item.icon});
    }
    places_->set_entries(std::move(place_entries));
}

std::string SzponterWindow::expand_user_path(const std::string &raw) const {
    std::string trimmed = trim(raw);
    if (trimmed.empty()) return home_dir_;
    if (trimmed == "~") return home_dir_;
    if (trimmed.rfind("~/", 0) == 0) {
        std::string base = home_dir_ == "/" ? std::string{} : home_dir_;
        return normalize_path(base + "/" + trimmed.substr(2));
    }
    return normalize_path(trimmed);
}

void SzponterWindow::navigate_to(const std::string &path) {
    std::string next = expand_user_path(path);
    if (next.front() != '/') {
        std::string base = current_path_.empty() ? home_dir_ : current_path_;
        next = normalize_path((base == "/" ? std::string{} : base) + "/" + next);
    }
    if (char *resolved = realpath(next.c_str(), nullptr)) {
        next = normalize_path(resolved);
        free(resolved);
    }
    if (!load_directory(next, false)) return;
    if (history_index_ < 0 || history_[history_index_] != current_path_) {
        history_.erase(history_.begin() + history_index_ + 1, history_.end());
        history_.push_back(current_path_);
        history_index_ = static_cast<int>(history_.size()) - 1;
    }
    navigation_state();
}

void SzponterWindow::visit(int direction) {
    int index = history_index_ + direction;
    if (index < 0 || index >= static_cast<int>(history_.size())) return;
    if (load_directory(history_[index], false)) {
        history_index_ = index;
        navigation_state();
    }
}

void SzponterWindow::go_up() {
    if (current_path_ == "/") return;
    auto slash = current_path_.find_last_of('/');
    if (slash != std::string::npos) navigate_to(slash == 0 ? "/" : current_path_.substr(0, slash));
}

void SzponterWindow::navigation_state() {
    back_->set_enabled(history_index_ > 0);
    forward_->set_enabled(history_index_ + 1 < static_cast<int>(history_.size()));
    up_->set_enabled(current_path_ != "/");
}

bool SzponterWindow::load_directory(const std::string &path, bool preserve_search) {
    std::string target = normalize_path(path);
    DIR *dir = opendir(target.c_str());
    if (!dir) {
        error_ = "Could not open \"" + target + "\": " + strerror(errno);
        update();
        return false;
    }
    bool same_dir = (current_path_ == target);
    current_path_ = target;
    files_.clear();
    error_.clear();

    while (auto *entry = readdir(dir)) {
        std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        std::string full = current_path_ == "/" ? current_path_ + name : current_path_ + "/" + name;
        struct stat lst {};
        if (lstat(full.c_str(), &lst) != 0) continue;

        bool is_sym = S_ISLNK(lst.st_mode);
        bool broken = false;
        struct stat eff = lst;
        if (is_sym) {
            struct stat tst {};
            if (stat(full.c_str(), &tst) == 0) eff = tst;
            else broken = true;
        }
        FileType ftype = broken ? FileType::Other : file_type(name, eff.st_mode);
        files_.push_back({name, full, ftype, eff.st_mode, static_cast<size_t>(eff.st_size),
                          !name.empty() && name.front() == '.', is_sym, broken});
    }
    closedir(dir);

    std::sort(files_.begin(), files_.end(), [](const auto &a, const auto &b) {
        if ((a.type == FileType::Directory) != (b.type == FileType::Directory))
            return a.type == FileType::Directory;
        std::string la = lower(a.name), lb = lower(b.name);
        if (la != lb) return la < lb;
        return a.name < b.name;
    });

    path_->set_text(current_path_);
    if (!same_dir && !preserve_search) search_->set_text({});

    int active_place = -1;
    for (size_t i = 0; i < shortcuts_.size(); ++i) {
        if (shortcuts_[i].path == current_path_) {
            active_place = static_cast<int>(i);
            break;
        }
    }
    places_->set_selected(active_place, false);

    std::string label;
    if (current_path_ == "/") label = "Filesystem";
    else if (current_path_ == home_dir_) label = "Home";
    else label = current_path_.substr(current_path_.find_last_of('/') + 1);
    set_title(label + " — Szponter");

    update_filter();
    return true;
}

void SzponterWindow::update_filter(const std::string &select_name) {
    std::vector<ListEntry> rows;
    visible_.clear();
    hidden_count_ = 0;
    auto query = lower(trim(search_->text()));
    int target_sel = -1;

    for (size_t i = 0; i < files_.size(); ++i) {
        const auto &entry = files_[i];
        if (!show_hidden_ && entry.is_hidden) {
            ++hidden_count_;
            continue;
        }
        if (!query.empty() && lower(entry.name).find(query) == std::string::npos) continue;

        std::string icon = ":file";
        std::string detail = entry.broken_symlink ? "Broken link" : file_size(entry.size);
        switch (entry.type) {
            case FileType::Directory:
                icon = ":folder";
                detail = entry.is_symlink ? "Folder (link)" : "Folder";
                break;
            case FileType::Image: icon = "szpontview"; break;
            case FileType::Text: icon = "szpontedit"; break;
            case FileType::DesktopApp: icon = "szpont"; break;
            case FileType::Executable: icon = "szponterm"; break;
            default: break;
        }
        if (!select_name.empty() && entry.name == select_name) {
            target_sel = static_cast<int>(rows.size());
        }
        rows.push_back({entry.name, detail, icon});
        visible_.push_back(i);
    }

    list_->set_entries(std::move(rows));
    if (target_sel >= 0) list_->set_selected(target_sel, false);
    update();
}

void SzponterWindow::open_item(const FileItem &item) {
    error_.clear();
    if (item.broken_symlink) {
        error_ = "Broken symbolic link: " + item.name;
        update();
        return;
    }
    if (item.type == FileType::Directory) {
        navigate_to(item.full_path);
        return;
    }
    using namespace SzpontDesktop;
    if (item.type == FileType::Executable) {
        if (XdgApp::launch_command({item.full_path}, current_path_) < 0)
            error_ = "Could not start \"" + item.name + "\": " + strerror(errno);
    } else if (item.type == FileType::DesktopApp) {
        auto app = XdgRegistry::load_entry(item.full_path);
        if (app.launch(DesktopConfig::load().terminal, {}, current_path_) < 0)
            error_ = "Could not start \"" + item.name + "\": " + strerror(errno);
    } else {
        auto mime = document_mime(item);
        auto app = XdgRegistry::default_application(mime);
        if (app.exec.empty()) {
            error_ = "No application is available for \"" + item.name + "\".";
        } else if (app.launch(DesktopConfig::load().terminal, item.full_path, current_path_) < 0) {
            error_ = "Could not start " + app.name + ": " + strerror(errno);
        }
    }
    update(status_);
}

void SzponterWindow::open_with() {
    using SzpontDesktop::XdgRegistry;
    auto &choice = *chooser_;
    error_.clear();
    if (!selected_item(choice.item) || (choice.mime = document_mime(choice.item)).empty()) {
        error_ = "Select a text document or a supported image.";
        update(status_);
        return;
    }
    choice.apps = XdgRegistry::scan_applications(choice.mime);
    if (choice.apps.empty()) {
        error_ = "No applications available for " + choice.mime;
        update(status_);
        return;
    }
    auto current = XdgRegistry::default_application(choice.mime, choice.apps);
    std::vector<ListEntry> entries;
    int selected = 0;
    for (const auto &app : choice.apps) {
        if (app.id == current.id) selected = static_cast<int>(entries.size());
        entries.push_back({app.name, app.id == current.id ? "Default" : app.id, app.icon});
    }
    choice.programs->set_entries(std::move(entries));
    choice.programs->set_selected(selected);
    choice.remember->set_checked(false);
    choice.remember->set_text("Remember for " + choice.mime);
    choice.set_visible(true);
    set_focus_scope(&choice);
    choice.programs->set_focus();
    update();
}

void SzponterWindow::open_terminal() {
    error_.clear();
    const char *program = access("/usr/bin/szponterm", X_OK) == 0 ? "/usr/bin/szponterm"
                        : access("/bin/szponterm", X_OK) == 0     ? "/bin/szponterm"
                                                                  : nullptr;
    if (!program) {
        error_ = "SzponTerm executable not found.";
        update();
        return;
    }
    if (SzpontDesktop::XdgApp::launch_command({program}, current_path_) < 0) {
        error_ = std::string("Could not launch terminal: ") + strerror(errno);
        update();
    }
}

void SzponterWindow::toggle_hidden() {
    show_hidden_ = !show_hidden_;
    hidden_btn_->set_style(show_hidden_ ? ButtonStyle::Primary : ButtonStyle::Default);
    update_filter();
}

void SzponterWindow::toggle_new_folder(bool show) {
    creating_folder_ = show;
    new_folder_name_->set_visible(show);
    create_folder_btn_->set_visible(show);
    cancel_folder_btn_->set_visible(show);
    if (show) {
        new_folder_name_->set_text({});
        name_edit_is_rename_ = false;
        name_edit_is_paste_ = false;
        create_folder_btn_->set_text("Create");
        layout_controls();
        new_folder_name_->set_focus();
    } else {
        layout_controls();
        list_->set_focus();
    }
    update();
}

void SzponterWindow::create_folder() {
    std::string name = trim(new_folder_name_->text());
    if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos) {
        error_ = "Invalid folder name.";
        update(status_);
        return;
    }
    if (name_edit_is_rename_) {
        std::string full = current_path_ == "/" ? "/" + name : current_path_ + "/" + name;
        if (renameat2(rename_target_.full_path.c_str(), full.c_str(), RENAME_NOREPLACE) != 0) {
            error_ = "Could not rename \"" + rename_target_.name + "\": " + strerror(errno);
            update(status_);
            return;
        }
        toggle_new_folder(false);
        load_directory(current_path_, true);
        update_filter(name);
        return;
    }
    if (name_edit_is_paste_) {
        paste_clipboard(name);
        toggle_new_folder(false);
        return;
    }
    std::string full = current_path_ == "/" ? "/" + name : current_path_ + "/" + name;
    if (mkdir(full.c_str(), 0755) != 0) {
        error_ = "Could not create \"" + name + "\": " + strerror(errno);
        update(status_);
        return;
    }
    if (name.front() == '.' && !show_hidden_) {
        show_hidden_ = true;
        hidden_btn_->set_style(ButtonStyle::Primary);
    }
    toggle_new_folder(false);
    if (load_directory(current_path_, true)) update_filter(name);
    list_->set_focus();
}

bool SzponterWindow::selected_item(FileItem &item) const {
    int sel = list_->selected();
    if (sel < 0 || static_cast<size_t>(sel) >= visible_.size()) return false;
    item = files_[visible_[sel]];
    return item.full_path != "/";
}

void SzponterWindow::begin_name_edit(const FileItem *item, bool paste) {
    if (dialog_->is_visible()) return;
    name_edit_is_rename_ = item != nullptr;
    name_edit_is_paste_ = paste;
    if (item) {
        rename_target_ = *item;
        new_folder_name_->set_text(item->name);
        create_folder_btn_->set_text("Rename");
    } else {
        new_folder_name_->set_text(clipboard_source_.substr(clipboard_source_.find_last_of('/') + 1));
        create_folder_btn_->set_text("Paste");
    }
    creating_folder_ = true;
    new_folder_name_->set_visible(true);
    create_folder_btn_->set_visible(true);
    cancel_folder_btn_->set_visible(true);
    layout_controls();
    new_folder_name_->set_focus();
    update();
}

void SzponterWindow::finish_name_edit() {
    if (creating_folder_) create_folder();
}

void SzponterWindow::copy_selected(bool cut) {
    FileItem item;
    if (!selected_item(item)) return;
    struct stat st{};
    if (lstat(item.full_path.c_str(), &st) != 0) {
        error_ = "Could not inspect \"" + item.name + "\": " + strerror(errno);
        update(status_);
        return;
    }
    clipboard_source_ = item.full_path;
    clipboard_device_ = st.st_dev;
    clipboard_inode_ = st.st_ino;
    clipboard_cut_ = cut;
    clipboard_valid_ = true;
    error_ = cut ? "Cut: " + item.name : "Copied: " + item.name;
    update(status_);
}

void SzponterWindow::paste_clipboard(const std::string &requested_name) {
    if (!clipboard_valid_) return;
    struct stat source_stat{};
    if (lstat(clipboard_source_.c_str(), &source_stat) != 0 || source_stat.st_dev != clipboard_device_ || source_stat.st_ino != clipboard_inode_) {
        error_ = "The source changed or disappeared.";
        clipboard_valid_ = false;
        update(status_);
        return;
    }
    std::string name = requested_name.empty() ? clipboard_source_.substr(clipboard_source_.find_last_of('/') + 1) : trim(requested_name);
    if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos) {
        error_ = "Invalid destination name.";
        update(status_);
        return;
    }
    std::string destination = current_path_ == "/" ? "/" + name : current_path_ + "/" + name;
    struct stat existing{};
    if (lstat(destination.c_str(), &existing) == 0) {
        dialog_->present("Name conflict", "Choose a new name for " + name, "Choose name", [this]() { begin_name_edit(nullptr, true); });
        return;
    }
    error_ = clipboard_cut_ ? "Moving…" : "Copying…";
    update(status_);
    auto result = clipboard_cut_ ? FileOperations::move(clipboard_source_, destination)
                                 : FileOperations::copy(clipboard_source_, destination);
    if (!result.ok) {
        error_ = (clipboard_cut_ ? "Move failed: " : "Copy failed: ") + result.detail;
        update(status_);
        return;
    }
    if (clipboard_cut_) clipboard_valid_ = false;
    error_.clear();
    if (load_directory(current_path_, true)) update_filter(name);
}

void SzponterWindow::prompt_delete_selected() {
    if (dialog_->is_visible()) return;
    int sel = list_->selected();
    if (sel < 0 || static_cast<size_t>(sel) >= visible_.size()) return;
    auto item = files_[visible_[sel]];
    if (item.full_path.empty() || item.full_path == "/") return;

    std::string title = item.is_symlink                  ? "Delete symbolic link?"
                      : item.type == FileType::Directory ? "Delete folder?"
                                                         : "Delete file?";
    std::string msg = (item.type == FileType::Directory && !item.is_symlink)
        ? "Permanently delete \"" + item.name + "\" and all its contents?"
        : "Permanently delete \"" + item.name + "\"?";
    dialog_->present(title, msg, "Delete", [this, item]() {
        std::string err;
        if (!remove_path(item.full_path, item.is_symlink, err)) {
            error_ = "Could not delete \"" + item.name + "\": " + err;
            update(status_);
            return;
        }
        load_directory(current_path_, true);
    });
}

void SzponterWindow::layout_controls() {
    int pad = ui_px(12);
    int gap = ThemeManager::instance().spacing();
    int row = ThemeManager::instance().control_height();
    int x = pad;
    int y = pad;

    struct ToolbarBtn {
        std::shared_ptr<Button> btn;
        int width;
    };
    const ToolbarBtn buttons[] = {
        {back_, ui_px(56)},
        {forward_, ui_px(56)},
        {up_, ui_px(48)},
        {home_btn_, ui_px(62)},
        {refresh_, ui_px(76)},
        {new_folder_btn_, ui_px(94)},
        {terminal_btn_, ui_px(84)},
        {hidden_btn_, ui_px(70)},
        {mode_, ui_px(88)},
        {rename_btn_, ui_px(72)},
        {copy_btn_, ui_px(62)},
        {cut_btn_, ui_px(56)},
        {paste_btn_, ui_px(68)},
        {open_with_btn_, ui_px(134)},
    };
    for (const auto &tb : buttons) {
        if (x + tb.width > width() - pad && x > pad) {
            x = pad;
            y += row + gap;
        }
        tb.btn->set_bounds({x, y, tb.width, row});
        x += tb.width + gap;
    }

    y += row + gap;
    int w = std::max(ui_px(200), width() - pad * 2);
    int filter = std::min(ui_px(198), w / 3);
    path_->set_bounds({pad, y, w - filter - gap, row});
    search_->set_bounds({pad + w - filter, y, filter, row});
    y += row + gap;

    if (creating_folder_) {
        int btn_w = ui_px(76);
        int name_w = std::max(ui_px(80), w - btn_w * 2 - gap * 2);
        new_folder_name_->set_bounds({pad, y, name_w, row});
        create_folder_btn_->set_bounds({pad + name_w + gap, y, btn_w, row});
        cancel_folder_btn_->set_bounds({pad + name_w + gap * 2 + btn_w, y, btn_w, row});
        y += row + gap;
    }

    int side = std::min(ui_px(168), w / 3);
    int list_h = std::max(ui_px(60), height() - y - ui_px(34));
    places_->set_bounds({pad, y, side, list_h});
    list_->set_bounds({pad + side + gap, y, w - side - gap, list_h});
    status_ = {pad, height() - ui_px(28), w, ui_px(22)};
    dialog_->arrange({0, 0, width(), height()});
    chooser_->arrange({0, 0, width(), height()});
}

void SzponterWindow::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    layout_controls();
}

void SzponterWindow::on_paint(Painter &painter) {
    Window::on_paint(painter);
    auto &theme = current_theme();
    std::string text;
    if (!error_.empty()) {
        text = error_;
    } else {
        text = std::to_string(visible_.size()) + (visible_.size() == 1 ? " item" : " items");
        if (hidden_count_ > 0 && !show_hidden_) {
            text += " (" + std::to_string(hidden_count_) + " hidden)";
        }
        if (visible_.empty() && search_->text().empty()) {
            text += " — Empty folder";
        } else {
            int sel = list_->selected();
            if (sel >= 0 && static_cast<size_t>(sel) < visible_.size()) {
                const auto &item = files_[visible_[sel]];
                text += "  |  " + item.name;
                if (item.broken_symlink) text += " (broken link)";
                else if (item.type == FileType::Directory) text += item.is_symlink ? " · Folder link" : " · Folder";
                else text += " · " + file_size(item.size);
            }
        }
    }
    painter.draw_text(status_, text, theme.caption_font(), error_.empty() ? theme.text_secondary() : theme.danger());
}

void SzponterWindow::on_key_down(KeyEvent &event) {
    auto key = event.keysym();
    auto mods = event.modifiers();

    if (chooser_->is_visible()) {
        if (key == XK_Escape) chooser_->cancel->on_click();
        event.accept();
        return;
    }

    if (dialog_->is_visible()) {
        if (key == XK_Escape) {
            dialog_->dismiss();
            event.accept();
        }
        return;
    }

    if (key == XK_Escape) {
        if (creating_folder_) {
            toggle_new_folder(false);
            event.accept();
            return;
        }
        if (focused_widget() == path_.get()) {
            path_->set_text(current_path_);
            error_.clear();
            list_->set_focus();
            update();
            event.accept();
            return;
        }
        if (focused_widget() == search_.get()) {
            if (!search_->text().empty()) search_->set_text({});
            else list_->set_focus();
            update_filter();
            event.accept();
            return;
        }
    }

    if (mods.ctrl) {
        if (key == XK_l || key == XK_L) { path_->set_focus(); event.accept(); return; }
        if (key == XK_f || key == XK_F) { search_->set_focus(); event.accept(); return; }
        if (key == XK_h || key == XK_H) { toggle_hidden(); event.accept(); return; }
        if (mods.shift && (key == XK_n || key == XK_N)) { toggle_new_folder(true); event.accept(); return; }
        if (key == XK_r || key == XK_R) { load_directory(current_path_, true); event.accept(); return; }
        if (key == XK_c || key == XK_C) { copy_selected(false); event.accept(); return; }
        if (key == XK_x || key == XK_X) { copy_selected(true); event.accept(); return; }
        if (key == XK_v || key == XK_V) { paste_clipboard(); event.accept(); return; }
    } else if (mods.alt) {
        if (key == XK_Left) { visit(-1); event.accept(); return; }
        if (key == XK_Right) { visit(1); event.accept(); return; }
        if (key == XK_Up) { go_up(); event.accept(); return; }
        if (key == XK_Home) { navigate_to(home_dir_); event.accept(); return; }
    } else {
        if (key == XK_F2 && focused_widget() == list_.get()) {
            FileItem item; if (selected_item(item)) begin_name_edit(&item);
            event.accept(); return;
        }
        if (key == XK_BackSpace && focused_widget() != path_.get() && focused_widget() != search_.get() &&
            focused_widget() != new_folder_name_.get()) {
            go_up();
            event.accept();
            return;
        }
        if (key == XK_Delete && focused_widget() == list_.get()) {
            prompt_delete_selected();
            event.accept();
            return;
        }
        if (key == XK_F3) { open_with(); event.accept(); return; }
        if (key == XK_F4) { open_terminal(); event.accept(); return; }
        if (key == XK_F5) { load_directory(current_path_, true); event.accept(); return; }
    }

    Window::on_key_down(event);
}

} // namespace Szponter
