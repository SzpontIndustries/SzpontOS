/* Confirmed publications, independent of the editable worksheet and export journal. */
#pragma once

#include "szpontcalc_io.hpp"
#include "DocumentLaunch.hpp"
#include <spawn.h>

namespace CalcDocument {

struct Handoff {
    enum class Kind { Sheet, Csv, Tsv, Text };
    enum class Action { Edit, Reveal };

    Target target;
    std::string bytes;
    Kind kind;

    const char *format() const {
        switch (kind) {
            case Kind::Csv: return "CSV";
            case Kind::Tsv: return "TSV";
            case Kind::Text: return "TXT";
            case Kind::Sheet: return Msg::szpontcalc_worksheet();
        }
        return "";
    }

    // Only explicit reinspection may supply a path without a version. A
    // relocated copy must match the published bytes, not today's worksheet.
    bool verify(Target &candidate) const {
        std::string disk;
        return local_import_path(candidate.path) &&
               read_sheet(candidate, disk, bytes.size()).empty() && disk == bytes;
    }

    pid_t launch(Action action, size_t line = 0, size_t column = 0) const {
        namespace Launch = SzpontDesktop::DocumentLaunch;
        if (!target.version) return -1;
        std::vector<Launch::File> files{{target.path, *target.version, target.parent}};
        std::vector<std::string> args;
        if (action == Action::Edit) {
            if (kind == Kind::Sheet) return -1;
            // Use the editor even when the default file handler is Calc.
            args = {"/usr/bin/szpontedit"};
            if (line) args.push_back("+" + std::to_string(line) + ":" + std::to_string(column));
            args.push_back(Launch::document_separator);
            args.push_back(target.path);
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
