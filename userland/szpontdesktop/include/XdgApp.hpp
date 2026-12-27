#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <sys/types.h>

namespace SzpontUI { struct X11Startup; }

namespace SzpontDesktop {

struct XdgAction {
    std::string id, name, icon, exec;
};

struct XdgApp {
    std::string id;            // XDG desktop ID without .desktop (vendor-tools-editor)
    std::string desktop_file;  // absolute path
    std::string application_dir; // owning applications root for MIME precedence
    std::string name;          // Display Name
    std::string generic_name;
    std::string comment;       // Description
    std::string exec;          // Executable command line
    std::string icon;          // Icon name / path / monogram symbol
    std::string categories;
    std::vector<std::string> mime_types;
    std::string startup_class;
    std::string try_exec;
    std::string path;          // Desktop Entry working directory
    bool terminal{false};
    bool no_display{false};
    bool hidden{false};
    std::vector<XdgAction> actions;
    std::vector<std::string> keywords;

    const XdgAction *find_action(const std::string &action_id) const;
    static constexpr const char *default_terminal = "/usr/bin/szponterm";
    // The terminal is one executable, not a shell command line.
    pid_t launch_action(const std::string &action_id, const std::string &terminal_bin = default_terminal) const;
    pid_t launch_desktop(const std::string &terminal_bin, const std::string &action_id,
                         SzpontUI::X11Startup &startup) const;
    pid_t launch(const std::string &terminal_bin = default_terminal,
                 const std::string &document = {}, const std::string &directory = {}) const;
    // One exec per call. Split selections at this limit (1 for %f/%u) so
    // callers can revalidate files and cancel between launches.
    size_t document_batch_size() const;
    enum class LaunchMode { Inherit, Detached };
    pid_t launch_documents(const std::vector<std::string> &documents,
                           const std::string &terminal_bin = default_terminal,
                           const std::string &directory = {}, LaunchMode mode = LaunchMode::Inherit) const;
    static pid_t launch_command(std::vector<std::string> args, const std::string &directory = {},
                                LaunchMode mode = LaunchMode::Inherit, SzpontUI::X11Startup *startup = nullptr);
};

class XdgRegistry {
public:
    // One version per MIME type, captured with the displayed application.
    class Version {
        friend class XdgRegistry;
        struct Layer {
            std::string path, defaults, added, removed;
            bool operator==(const Layer &other) const {
                return path == other.path && defaults == other.defaults &&
                       added == other.added && removed == other.removed;
            }
        };
        // Only the primary desktop in CONFIG_HOME is writable. Keep the
        // remaining sources even when none of their IDs can currently run.
        std::string directory, filename, mime, lines;
        std::vector<Layer> inherited;
        std::vector<std::string> handlers; // ordered desktop paths, including inherited choices
    public:
        bool valid() const { return !directory.empty(); }
    };
    using Versions = std::map<std::string, Version>;
    using Choices = std::map<std::string, std::string>; // empty ID removes the override
    enum class UpdateStatus { Failed, Conflict, Unchanged, Published, PublishedUnsynced };
    struct Result {
        UpdateStatus status{UpdateStatus::Failed};
        int error{};
        std::string mime;
        Version current; // conflicting version, for explicit rebase
    private:
        friend class XdgRegistry;
        Versions before, after;
    };
    static int read_version(const std::string &mime, Version &version);
    static Result update_defaults(const Choices &choices, const Versions &base);
    static Result rollback_defaults(const Result &published);
    static const std::vector<std::string> &document_types();
    static std::string document_type(const std::string &name, const std::string &probe_path = {});
    static XdgApp load_entry(const std::string &path);
    // Called before reading each directory so concurrent edits are observable.
    using DirectoryObserver = std::function<bool(const std::string &)>; // false cancels the scan
    static std::vector<XdgApp> scan_menu(const DirectoryObserver &observe);
    static std::vector<XdgApp> scan_applications(const std::string &mime_type = {});
    static std::vector<XdgApp> scan_applications(const std::string &mime_type, Version &version, int &error);
    struct AutostartVersion;
    struct AutostartEntry {
        XdgApp app, system; // effective entry and first masked system entry, if any
        std::string skip_reason;
        bool user{}, editable{}, default_enabled{};
        bool active() const { return skip_reason.empty(); }
    private:
        friend class XdgRegistry;
        std::shared_ptr<AutostartVersion> version;
    };
    static std::vector<AutostartEntry> autostart_entries();
    // Registers a guarded undo even on a post-publication sync error.
    static int update_autostart(const AutostartEntry &entry, bool enable, std::function<bool()> &undo);
    static std::vector<XdgApp> scan_autostart();
    static XdgApp default_application(const std::string &mime_type, int *read_error = nullptr);
    static XdgApp default_application(const std::string &mime_type, const std::vector<XdgApp> &candidates,
                                      int *read_error = nullptr, Version *version = nullptr);
    static bool set_default(const std::string &mime_type, const std::string &id);
    static bool reset_default(const std::string &mime_type);
    static const XdgApp *find_by_id(const std::vector<XdgApp> &apps, const std::string &id);
private:
    static Result transact(const Choices &choices, const Versions &base, const Versions *restore);
    static std::vector<XdgApp> resolve(const std::string &mime, Version *version, int *error,
                                       const std::string *user_data = nullptr);
};

} // namespace SzpontDesktop
