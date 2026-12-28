/* Confirmed publications, independent of the editable worksheet and export journal. */
#pragma once

#include "szpontcalc_io.hpp"
#include "DocumentLaunch.hpp"
#include <spawn.h>

namespace CalcDocument {

struct Handoff {
    Target target;
    std::string bytes;
    bool csv;

    // Only explicit reinspection may supply a path without a version. A
    // relocated copy must match the published bytes, not today's worksheet.
    bool verify(Target &candidate) const {
        std::string disk;
        return local_import_path(candidate.path) &&
               read_sheet(candidate, disk, bytes.size()).empty() && disk == bytes;
    }

    pid_t launch() const {
        namespace Launch = SzpontDesktop::DocumentLaunch;
        if (!target.version) return -1;
        std::vector<Launch::File> files{{target.path, *target.version, target.parent}};
        std::vector<std::string> args;
        if (csv) {
            // Explicit editor choice, even when the default CSV handler is Calc.
            args = {"/usr/bin/szpontedit", Launch::document_separator, target.path};
            if (!Launch::attach(args, files)) return -1;
        } else if (!Launch::opener_arguments(files, true, args)) return -1;
        std::vector<char *> argv;
        for (auto &arg : args) argv.push_back(arg.data());
        argv.push_back(nullptr);
        pid_t pid;
        return posix_spawn(&pid, argv.front(), nullptr, nullptr, argv.data(), environ) ? -1 : pid;
    }
};

} // namespace CalcDocument
