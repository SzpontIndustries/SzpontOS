#pragma once

#include <string>
#include <vector>
#include <sys/types.h>

namespace SzpontDesktop {

struct XdgApp {
    std::string id;            // e.g. "szponterm"
    std::string desktop_file;  // absolute path
    std::string name;          // Display Name
    std::string generic_name;
    std::string comment;       // Description
    std::string exec;          // Executable command line
    std::string icon;          // Icon name / path / monogram symbol
    std::string categories;
    std::vector<std::string> mime_types;
    std::string startup_class;
    std::string try_exec;
    bool terminal{false};
    bool no_display{false};

    pid_t launch(const std::string &terminal_bin = "/usr/bin/szponterm",
                 const std::string &document = {}, const std::string &directory = {}) const;
    static pid_t launch_command(std::vector<std::string> args, const std::string &directory = {});
};

class XdgRegistry {
public:
    static XdgApp load_entry(const std::string &path);
    static std::vector<XdgApp> scan_applications(const std::string &mime_type = {});
    static XdgApp default_application(const std::string &mime_type);
    static const XdgApp *find_by_id(const std::vector<XdgApp> &apps, const std::string &id);
};

} // namespace SzpontDesktop
