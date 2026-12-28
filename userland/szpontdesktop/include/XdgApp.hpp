#pragma once
#include "DocumentLaunch.hpp"
#include "StartupSchedule.hpp"

#include <functional>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <sys/types.h>

namespace SzpontUI { struct X11Startup; }

namespace SzpontDesktop {

// SZWORK01 embeds an SZCALC06 snapshot with a little-endian flags word.
// Only identify the envelope here; Calc validates the payload and checksum.
namespace CalcWork {
inline constexpr std::string_view magic = "SZWORK01";
inline constexpr std::string_view snapshot = "SZCALC06";
inline bool has_header(std::string_view bytes) {
    constexpr auto flags = magic.size() + snapshot.size();
    return bytes.size() >= flags + 8 && bytes.substr(0, magic.size()) == magic &&
           bytes.substr(magic.size(), snapshot.size()) == snapshot &&
           bytes.substr(flags + 1, 7).find_first_not_of('\0') == bytes.npos;
}
} // namespace CalcWork

// Shared by the bounded MIME probe and the full editor decoder. A sample
// may include lookahead bytes; never start another scalar in the lookahead.
namespace Utf16 {
inline bool has_bom(std::string_view bytes) {
    return bytes.substr(0, 2) == "\xff\xfe" || bytes.substr(0, 2) == "\xfe\xff";
}

inline bool text_scalar(unsigned c) {
    return c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
           (c >= 32 && (c < 127 || c >= 160) && c != 0xfffe && c != 0xffff);
}

template<class Emit>
bool read_text(std::string_view bytes, size_t limit, Emit emit) {
    if (!has_bom(bytes)) return false;
    const bool little = bytes[0] == '\xff';
    size_t i = 2;
    auto unit = [&]() -> unsigned {
        unsigned a = static_cast<unsigned char>(bytes[i++]);
        unsigned b = static_cast<unsigned char>(bytes[i++]);
        return little ? a | (b << 8) : (a << 8) | b;
    };
    while (i < bytes.size() && i < limit) {
        if (bytes.size() - i < 2) return false;
        unsigned c = unit();
        if (c >= 0xd800 && c <= 0xdfff) {
            if (c >= 0xdc00 || bytes.size() - i < 2) return false;
            unsigned low = unit();
            if (low < 0xdc00 || low > 0xdfff) return false;
            c = 0x10000 + ((c - 0xd800) << 10) + low - 0xdc00;
        }
        if (!text_scalar(c) || !emit(c)) return false;
    }
    return true;
}
} // namespace Utf16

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
    // Nano needs a resolved target snapshot too, but cannot read an envelope.
    enum class Receiver { External, Editor, Viewer, Nano, Calculator };
    Receiver document_receiver() const;
    // Position syntax is independent of the versioned DocumentLaunch protocol.
    enum class PositionFormat { Unsupported, SzpontEdit, Nano };
    PositionFormat position_format() const;
    pid_t launch_documents(const std::vector<DocumentLaunch::File> &documents,
                           const std::string &terminal_bin = default_terminal,
                           const std::string &directory = {}, LaunchMode mode = LaunchMode::Inherit,
                           int nano_completion = -1) const;
    static pid_t launch_command(std::vector<std::string> args, const std::string &directory = {},
                                LaunchMode mode = LaunchMode::Inherit, SzpontUI::X11Startup *startup = nullptr);
};

// Keep libc's process-wide collation fixed for the duration of one sort.
class XdgNameOrder {
public:
    XdgNameOrder();
    ~XdgNameOrder();
    XdgNameOrder(const XdgNameOrder &) = delete;
    XdgNameOrder &operator=(const XdgNameOrder &) = delete;
    bool operator()(const XdgApp &a, const XdgApp &b) const;
    const char *locale() const;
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
        // The parent override can change in the same atomic publication.
        std::string directory, filename, mime, lines, parent_lines;
        std::vector<Layer> inherited;
        std::vector<std::string> handlers; // ranked choices, then discovered paths in byte order
        bool local_default{};
        file_version_t profile{}, parent{};
        bool guard_profile{};
    public:
        bool valid() const { return !directory.empty(); }
        bool has_local_default() const { return local_default; }
        // Unlike has_local_default(), include stale IDs. Refuse lossy list conversion.
        bool stored_default(std::string &desktop) const;
        // Batch restores require one profile generation, even across unrelated keys.
        bool require_profile(const Version &base);
        bool same_association(const Version &base) const;
    };
    using Versions = std::map<std::string, Version>;
    using Choices = std::map<std::string, std::string>; // empty ID removes the override
    enum class UpdateStatus { Failed, Conflict, Unchanged, Published, PublishedUnsynced, Indeterminate };
    struct Result {
        UpdateStatus status{UpdateStatus::Failed};
        int error{};
        std::string mime;
        Version current; // conflicting version, for explicit rebase
    private:
        friend class XdgRegistry;
        std::string directory, filename, original, pending_temp;
        file_version_t parent{}, previous{}, staged{};
    };
    // ENOTRECOVERABLE: unresolved publication; EINPROGRESS: published, sync pending.
    static int read_version(const std::string &mime, Version &version);
    // A staging hook owns the enclosing transaction and its recovery log.
    using BeforeDefaults = std::function<int(const std::string &, const file_version_t &)>;
    static std::string defaults_path();
    static Result update_defaults(const Choices &choices, const Versions &base, const BeforeDefaults &before = {});
    static Result update_checked_defaults(const Choices &choices, const Versions &base,
                                          const std::function<int()> &check);
    // Stage the enclosing journal once; repeat selection checks on each publication attempt.
    static Result transact(const Choices &choices, const Versions &base, const BeforeDefaults &before,
                           const std::function<int()> &check = {});
    static Result rollback_defaults(const Result &published);
    enum class DefaultIssue { InvalidValue, Ambiguous, MissingDesktop, InvalidDesktop,
                              Hidden, ProgramUnavailable, UnsupportedMime, Removed };
    struct DefaultAudit {
        std::string mime, stored, effective; // desktop IDs include the suffix; empty effective means no handler
        DefaultIssue issue{DefaultIssue::MissingDesktop};
    };
    using Audit = std::vector<DefaultAudit>; // only problematic local overrides
    static bool valid_id(std::string_view id); // without .desktop
    static Result audit_defaults(const std::vector<std::string> &types, Audit &issues);
    // Empty replacement restores inheritance. Healthy local choices are never rewritten.
    static Result repair_defaults(const std::vector<std::string> &types, const std::string &replacement,
                                  bool preview, Audit &issues);
    static constexpr const char *settings_mime = "application/x-szpont-settings";
    static constexpr std::string_view settings_header = "SzpontSettings/1\n";
    static constexpr const char *grep_report_mime = "application/x-szpont-grep-report";
    static constexpr std::string_view grep_report_header{"SZGREP1", 8}; // Include the field delimiter.
    static constexpr const char *calc_mime = "application/x-szpontcalc";
    static constexpr const char *calc_work_mime = "application/x-szpontcalc-work";
    static constexpr std::string_view calc_header = "SzpontCalc 1";
    static const std::vector<std::string> &document_types();
    static std::string_view document_parent(std::string_view mime);
    static std::string document_type(const std::string &name, const std::string &probe_path = {});
    // Empty with error == 0 means unsupported content, EAGAIN means a stale sample.
    static std::string document_type(const std::string &name, const std::string &probe_path, int &error);
    static XdgApp load_entry(const std::string &path);
    // Called before reading each directory so concurrent edits are observable.
    using DirectoryObserver = std::function<bool(const std::string &)>; // false cancels the scan
    static std::vector<XdgApp> scan_menu(const DirectoryObserver &observe);
    static std::vector<XdgApp> scan_menu(const DirectoryObserver &observe, int &error);
    static std::vector<XdgApp> scan_applications(const std::string &mime_type = {});
    static std::vector<XdgApp> scan_applications(const std::string &mime_type, Version &version, int &error);
    struct AutostartVersion;
    struct AutostartEntry {
        XdgApp app, system; // effective entry and first masked system entry, if any
        std::string skip_reason;
        bool user{}, editable{}, default_enabled{};
        StartupSchedule schedule, default_schedule;
        StartupPreference preference() const { return {active(), schedule}; }
        bool same_profile(const AutostartEntry &other) const;
        bool active() const { return skip_reason.empty(); }
    private:
        friend class XdgRegistry;
        std::shared_ptr<AutostartVersion> version;
    };
    static std::vector<AutostartEntry> autostart_entries();
    // A failed file still masks its ID. A failed directory cannot establish
    // precedence at all. Only error == 0 completes login, even for an empty list.
    static std::vector<AutostartEntry> autostart_entries(int &error, const DirectoryObserver &observe = {});
    struct AutostartChange {
        std::string path, sibling;
        file_version_t parent, previous, staged; // absent staged = move mask to sibling
    };
    using BeforeAutostart = std::function<int(const AutostartChange &, const std::string *replacement)>;
    using ScheduleEdits = std::vector<std::pair<const AutostartEntry *, StartupSchedule>>;
    static int update_schedules(const ScheduleEdits &edits, const BeforeAutostart &before);
    static int update_autostart(const AutostartEntry &entry, bool enable, const BeforeAutostart &before);
    static std::vector<XdgApp> scan_autostart();
    static std::vector<XdgApp> scan_autostart(int &error, const DirectoryObserver &observe = {});
    static XdgApp default_application(const std::string &mime_type, int *read_error = nullptr);
    // Refuse pending publications instead of recovering them during a filter.
    static XdgApp read_only_default(const std::string &mime, Version &version, int &error);
    static XdgApp default_application(const std::string &mime_type, const std::vector<XdgApp> &candidates,
                                      int *read_error = nullptr, Version *version = nullptr);
    static bool set_default(const std::string &mime_type, const std::string &id);
    static bool reset_default(const std::string &mime_type);
    static const XdgApp *find_by_id(const std::vector<XdgApp> &apps, const std::string &id);
private:
    static Result inspect_defaults(const std::vector<std::string> &types, Audit &issues,
                                   const std::string *replacement, bool preview);
    static std::vector<XdgApp> resolve(const std::string &mime, Version *version, int *error,
                                        const std::string *user_data = nullptr, DefaultAudit *audit = nullptr,
                                        bool read_only = false);
};

namespace XdgCli {
enum ExitCode { Usage = 1, DocumentError, AssociationError, LaunchError, Cancelled,
                Conflict, PublishedUnsynced, PartialLaunch };

struct Document {
    const char *tool;
    std::string operand, path, parent, mime;
    file_version_t version{}, directory{};
    bool approved{}, folder{};

    explicit Document(const char *name) : tool(name) {}
    int invalid() const { return approved ? DocumentLaunch::stale_result : DocumentError; }
    bool fail(const char *reason) const;
    bool current() const;
    bool require_utf8() const;
    bool probe(std::string &type) const;
    bool prepare(const char *arg, const DocumentLaunch::File *approval = nullptr, bool containing_folder = false);
};

int registry_error(const char *tool, const std::string &mime, int error);
int resolve(const char *tool, const std::string &mime, std::vector<XdgApp> &apps,
            bool only_default, XdgRegistry::Version &version);
const XdgApp *select_app(const char *tool, const std::string &mime, const std::vector<XdgApp> &apps,
                         const std::string &id);
int report_update(const char *tool, const XdgRegistry::Result &result);
} // namespace XdgCli

} // namespace SzpontDesktop
