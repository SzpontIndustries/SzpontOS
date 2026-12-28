#include "Config.hpp"
#include "MimeHistoryUpdate.hpp"
#include "OpenCollectionRoot.hpp"
#include "OpenDirectoryExpansion.hpp"
#include "OpenRemainder.hpp"
#include "XdgApp.hpp"
#include "NanoCompletion.hpp"
#include "OpenDispatchJournal.hpp"
#include "OpenPositionBatch.hpp"
#include "OpenCollectionReport.hpp"
#include "../../szponter/DocumentSearch.hpp"
#include "../../szponter/RevealSelection.hpp"
#include "OpenClipboardInput.hpp"
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <charconv>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <paths.h>
#include <set>
#include <signal.h>
#include <string_view>
#include <tuple>
#include <unistd.h>
#include <X11/Xlib.h>

using namespace SzpontDesktop;

using namespace SzpontDesktop::XdgCli;

namespace SzpontDesktop::Collection {
constexpr const char *usage =
    "Usage: xdg-open [--list | --query | --reset | --choose | --app ID] [--remember] [--] PATH|file:///PATH ...\n"
    "       xdg-open [--list | --query | --reset | --choose | --app ID] [--remember] (--files0-from=FILE | --clipboard-files)\n"
    "       xdg-open --review [--print0 | --export-selected0=FILE | --choose | --app ID] ([--] PATH... | --files0-from=FILE | --positions0-from=FILE)\n"
    "       xdg-open (--filter-mime TYPE | --filter-app ID) ([--] PATH... | --files0-from=FILE | --positions0-from=FILE)\n"
    "       xdg-open [--choose | --app ID] [--remember] +LINE[:COLUMN] [--] PATH|file:///PATH\n"
    "       xdg-open [--choose | --app ID] [--state=FILE | --report=FILE | --remaining0=FILE] --positions0-from=FILE\n"
    "       xdg-open [--review] [--print0 | --choose | --app ID] --match-report-from=FILE\n"
    "       xdg-open --show-in-folder [--] PATH|file:///PATH ...\n"
    "       xdg-open --show-in-folder [--review [--state=FILE]] --files0-from=FILE [--base-directory=DIR]\n"
    "                         Review folders as workspaces and files as selections in one window per folder.\n"
    "                         On resume, --index selects the whole approved window group.\n"
    "       xdg-open --show-in-folder [--preview | [--review] [--state=FILE | --report=FILE]] (--positions0-from=FILE | --match-report-from=FILE)\n"
    "  --show-in-folder       Open each containing folder once; select matching documents in Szponter\n"
    "                         Validate every position; select each file once. Use --review to pick hits.\n"
    "  --preview              List verified folders and selections for positions or matches without launching.\n"
    "  --clipboard-files      Use local X11 clipboard files instead of --files0-from (no --base-directory).\n"
    "                         Cut never moves files. Same review, filters, reports and journal options.\n"
    "                         5 seconds per transfer, 8 MiB encoded, 4096 paths / 512 KiB decoded.\n"
    "  --files0-from=FILE     Read NUL-terminated literal paths from FILE (- for stdin)\n"
    "  --expand-directories   With --review --files0-from, scan folders in byte order, without links\n"
    "                         (32 levels, 8192 children, 4096 records, 512 KiB). Retry unavailable\n"
    "                         branches during review or save them to a new --remaining0 file.\n"
    "  --positions0-from=FILE Read literal PATH NUL LINE NUL COLUMN NUL records (- for stdin)\n"
    "                         SZPOS1 binds each position to an exact file version; encoding is optional.\n"
    "                         SzpontEdit groups up to 512 tabs; repeated files keep all positions.\n"
    "                         System nano opens each match separately (UTF-8).\n"
    "                         Both input formats: at most 4096 records and 512 KiB including NULs.\n"
    "  --base-directory=DIR   For either input format, require relative paths beneath DIR (no ..)\n"
    "                         Filters, --print0 and --remaining0 preserve the literal records.\n"
    "  --remaining0=FILE      Save pending paths in input order; retry with --files0-from, or\n"
    "                         --positions0-from for collections with line and column fields.\n"
    "                         Same limits; empty on success. Excludes unselected and stale documents.\n"
    "                         Retry from the same directory or specify the collection base again.\n"
    "                         Repeat --show-in-folder if needed.\n"
    "  --report=FILE          Create a new versioned collection report (instead of --remaining0 or --state)\n"
    "                         Preserve --positions0-from records; open eligible entries even if others fail.\n"
    "                         Cannot be combined with --remember or a single +LINE position.\n"
    "  --review-report=FILE   Show original indices, outcomes, escaped operands and saved positions\n"
    "    --index=N --replace-with=PATH  Preview a literal path for one pending record (no links)\n"
    "    --apply              Save this correction without launching; then use --retry-report\n"
    "  --retry-report=FILE    Retry failures with current defaults or --app ID, updating FILE\n"
    "  --relocate-base=DIR    With --review-report, preview a new root without writing or launching.\n"
    "                         With --retry-report, save and retry matching records under DIR.\n"
    "                         Rooted reports only; no links in records. Copies require explicit approval.\n"
    "  --index=N[,N...]       Restrict resume, retry or export to original 1-based indices (repeatable)\n"
    "  --report-version=HEX   Require the reviewed report revision for retry\n"
    "  --accept-changed       Approve changed documents or directories for indexed retries or repairs\n"
    "  --line N [--column N]  Same as +LINE[:COLUMN] for one file in SzpontEdit or system nano (UTF-8)\n"
    "                         Lines and character columns start at 1; column defaults to 1\n"
    "  --list       List compatible applications per MIME type (* = default)\n"
    "  --query      Print MIME type and default application ID\n"
    "  --filter-mime TYPE  Match the exact detected MIME type\n"
    "  --filter-app ID     Match the effective default application (optional .desktop suffix)\n"
    "               Both filters write NUL-terminated records in input order without opening them.\n"
    "  --reset      Remove account overrides without opening documents\n"
    "  --choose     Choose once per MIME type on the controlling terminal\n"
    "  --match-report-from=FILE Review grep --match-report results (- for stdin; 4096 M+C, 512 KiB).\n"
    "               Use l TEXT or i TEXT to search paths, matches and context. Stale hits are skipped.\n"
    "               --print0 exports positions; --filter-mime or --filter-app filters without prompts.\n"
    "               --state journals selected hits; --remaining0 saves pending positions0 records.\n"
    "               --report=FILE saves encoded matches without prompting unless --review is set.\n"
    "               --non-interactive rejects conflicts before launch unless --report is set.\n"
    "               With --review choose one encoding per document or d to defer all its hits.\n"
    "               Use --review --retry-report=FILE to resolve pending conflicts.\n"
    "               grep --match-report --report-context -C2 pattern file | xdg-open --match-report-from=-\n"
    "  --review     Review up to 4096 records (512 KiB) on /dev/tty; each position is independent\n"
    "               y selects a group, n skips it, l lists records, i selects individually, q cancels all\n"
    "               Append a space and text to l or i to match part of a path or +LINE:COLUMN.\n"
    "  --print0     With --review, export selected paths or original position records in input order\n"
    "               instead of opening; no default application required\n"
    "  --export-selected0=FILE With --review, save selected records to a new manifest without launching.\n"
    "                         Paths and clipboard files produce files0; positions and grep hits produce\n"
    "                         positions0 without grep context. Paths are absolute unless --export-base is set.\n"
    "  --app ID     Open once with a compatible desktop ID\n"
    "  --remember   Save --choose or --app selections for this account\n"
    "               Review or undo saved choices and resets with xdg-mime history / undo\n"
    "  --state=FILE Create a new dispatch journal instead of --remaining0; only selected paths can resume\n"
    "  --resume=FILE [--index=N[,N...]] [--review] [--retry-unknown]\n"
    "               Resume pending records in journal order. Review narrows the indexed selection;\n"
    "               use i for individual positions. Unselected records remain pending.\n"
    "               Changes are shown before launch. With --review, k pins the saved application,\n"
    "               u approves its updated entry, d accepts the current default, n defers the group.\n"
    "               Review also confirms changed same-type documents at the saved location.\n"
    "  --review-state=FILE Show every journal record, saved text position and result\n"
    "    --relocate-base=DIR  Preview pending records beneath a new base (rooted journals only)\n"
    "    --index=N --replace-with=PATH  Preview one literal replacement (except files0 window groups)\n"
    "    --apply              Save eligible corrections without launching; then use --resume\n"
    "                         Changed identities require --index=N --accept-changed. MIME and app must match.\n"
    "                         No symlinks. Unknown deliveries still require --retry-unknown on resume.\n"
    "  --discard=FILE Remove a dispatch journal without launching anything\n"
    "  --export-pending0=FILE With --review-report or --review-state, create a new NUL list without\n"
    "                         launching or updating the source. Defaults to absolute paths, saved positions\n"
    "                         and corrections; supports --index and --relocate-base. Stale entries\n"
    "                         block export. Retry with --files0-from or --positions0-from as indicated.\n"
    "                         Folder match reports export verified positions, without grep context.\n"
    "  --export-base=DIR      Write --export-selected0 or --export-pending0 paths relative to DIR.\n"
    "                         All selected paths must be beneath DIR without symlinks. After moving\n"
    "                         the project, retry with --base-directory pointing to its new location.\n"
    "  --retry-unknown Include unknown deliveries in retries or exports (may open duplicates)\n";

#include "GrepMatchReport.hpp"
#include "GrepMatchReview.hpp"

struct OpenDocument;
struct Options {
    using RepairDocument = OpenDocument;
    int nano_completion{-1};
    static constexpr size_t max_paths = OpenPositionBatch::max_records, max_bytes = OpenPositionBatch::max_bytes;
    Mode mode{Mode::Open};
    Position position;
    bool remember{};
    std::string id;
    const char *files0_from{};
    std::optional<OpenDirectoryExpansion> expansion;
    std::optional<OpenClipboardInput> clipboard;
    bool positioned_list{};
    std::unique_ptr<GrepMatchReview> grep;
    std::vector<Position> positions;
    // Preserve decimal spelling (including leading zeroes) for NUL output.
    std::vector<std::string> position_records;
    // Selected SZPOS1 records stay pending even if a late version check
    // removes them from an editor run before the surviving files launch.
    std::set<size_t> pending_positions;
    const char *base_directory{};
    OpenCollectionRoot root;
    const char *remaining0{};
    const char *export_pending{};
    const char *export_selected{};
    const char *export_target() const { return export_selected ? export_selected : export_pending; }
    std::optional<file_version_t> manifest_version;
    const char *export_base{};
    OpenCollectionRoot export_root;
    OpenRemainder report;
    std::vector<std::string> operands;
    std::vector<DocumentLaunch::File> approved;
    bool folder{};
    bool preview{};
    bool reveal_positions() const { return folder && positioned_list; }
    bool folder_project{};
    bool szponter_selection() const { return folder_project || reveal_positions(); }
    bool review{};
    const char *state{}, *resume{}, *review_state{}, *discard{};
    const char *replacement{};
    bool apply{};
    bool retry_unknown{};
    OpenCollectionReport failures;
    bool restore_matches(std::string_view data, OpenCollectionReport &) {
        grep = std::make_unique<GrepMatchReview>();
        int fd = OpenPositionBatch::sealed_input("xdg-open-matches", data);
        if (fd < 0) return false;
        bool ok = read_paths(fd);
        return !close(fd) && ok;
    }

    bool filtering() const { return mode == Mode::FilterMime || mode == Mode::FilterApp; }

    bool parse(int argc, char **argv) {
        bool non_interactive = false;
        if (DocumentLaunch::present(argc, argv)) {
            // The envelope binds the mode, operand order and both versions for
            // every path. Only plain document opens may carry multiple paths.
            if (argc < 4) return false;
            int action = 2;
            if (argv[action][0] == '+') {
                if (argc != 5 || !position.parse(argv[action])) return false;
                ++action;
            }
            folder = !strcmp(argv[action], DocumentLaunch::containing_folder);
            const int first = action + 1;
            if (folder && (position.line || argc - first != 1)) return false;
            if (!folder && strcmp(argv[action], DocumentLaunch::document_separator)) return false;
            if (!DocumentLaunch::decode(argc, argv, first, DocumentLaunch::opener, approved)) return false;
            operands.assign(argv + first, argv + argc);
            return true;
        }
        constexpr std::string_view base_prefix = "--base-directory=";
        constexpr std::string_view remaining_prefix = "--remaining0=";
        bool options = true;
        for (int i = 1; i < argc; ++i) {
            std::string_view arg(argv[i]);
            if (options && !arg.empty() && arg.front() == '+') {
                if (!position.parse(arg)) return invalid_position();
            } else if (!options || arg.empty() || arg.front() != '-') operands.push_back(argv[i]);
            else if (arg == "--") options = false;
            else if (arg == "--base-directory" || arg.substr(0, base_prefix.size()) == base_prefix) {
                if (base_directory) return false;
                if (arg == "--base-directory") {
                    if (++i == argc) return false;
                    base_directory = argv[i];
                } else base_directory = argv[i] + base_prefix.size();
                if (!*base_directory) return false;
            }
            else if (auto key = arg.substr(0, arg.find('=')); key == "--export-pending0" || key == "--export-selected0") {
                if (export_target() || (key == arg && ++i == argc)) return false;
                const char *target = key == arg ? argv[i] : argv[i] + key.size() + 1;
                if (!*target || !strcmp(target, "-")) return false;
                if (key == "--export-pending0") export_pending = target;
                else {
                    if (mode != Mode::Open) return false;
                    mode = Mode::Print0;
                    export_selected = target;
                }
            }
            else if (arg == "--export-base" || arg.find("--export-base=") == 0) {
                if (export_base || (arg == "--export-base" && ++i == argc)) return false;
                export_base = arg == "--export-base" ? argv[i] : argv[i] + sizeof("--export-base=") - 1;
                if (!*export_base) return false;
            }
            else if (arg == "--remaining0" || arg.substr(0, remaining_prefix.size()) == remaining_prefix) {
                if (remaining0) return false;
                if (arg == "--remaining0") {
                    if (++i == argc) return false;
                    remaining0 = argv[i];
                } else remaining0 = argv[i] + remaining_prefix.size();
                if (!*remaining0 || !strcmp(remaining0, "-")) return false;
            }
            else if (arg == "--clipboard-files") {
                if (files0_from) return false;
                clipboard.emplace();
                files0_from = argv[i]; // Literal collection source; load_paths bypasses file I/O.
            }
            else if (auto key = arg.substr(0, arg.find('=')); key == "--files0-from" || key == "--positions0-from" ||
                     key == "--match-report-from") {
                if (files0_from || (key == arg && ++i == argc)) return false;
                if (key == "--match-report-from") grep = std::make_unique<GrepMatchReview>();
                positioned_list = key != "--files0-from";
                files0_from = key == arg ? argv[i] : argv[i] + key.size() + 1;
                if (!*files0_from) return false;
            }
            else if (arg == "--nano-completion-fd") {
                if (nano_completion >= 0 || ++i == argc || (nano_completion = NanoCompletion::receive_fd(argv[i])) < 0)
                    return false;
            }
            else if (arg == "--line" || arg == "--column") {
                auto &value = arg == "--line" ? position.line : position.column;
                if (++i == argc || !Position::number(argv[i], value)) return invalid_position();
            }
            else if (arg == "--show-in-folder" && !folder) folder = true;
            else if (arg == "--preview" && !preview) preview = true;
            else if (arg == "--review" && !review) review = true;
            else if (arg == "--expand-directories" && !expansion) expansion.emplace();
            else if (arg == "--non-interactive" && !non_interactive) non_interactive = true;
            else if (arg == "--retry-unknown" && !retry_unknown) retry_unknown = true;
            else if (arg == "--accept-changed" && !failures.accept) failures.accept = true;
            else if (arg == "--apply" && !apply) apply = true;
            else if (arg == "--replace-with" || arg.find("--replace-with=") == 0) {
                if (replacement || (arg == "--replace-with" && ++i == argc)) return false;
                replacement = arg == "--replace-with" ? argv[i] : argv[i] + sizeof("--replace-with=") - 1;
                if (!*replacement) return false;
            }
            else if (arg == "--relocate-base" || arg.find("--relocate-base=") == 0) {
                if (failures.relocate) return false;
                if (arg == "--relocate-base" && ++i == argc) return false;
                failures.relocate = arg == "--relocate-base" ? argv[i] : argv[i] + sizeof("--relocate-base=") - 1;
                if (!*failures.relocate) return false;
            }
            else if (arg.find("--report-version=") == 0 && failures.expected_revision.empty()) {
                auto value = arg.substr(sizeof("--report-version=") - 1);
                if (value.size() != 64 || value.find_first_not_of("0123456789abcdef") != value.npos) return false;
                failures.expected_revision = value;
            }
            else if (arg == "--index" || arg.find("--index=") == 0) {
                if (arg == "--index" && ++i == argc) return false;
                auto list = arg == "--index" ? std::string_view(argv[i]) : arg.substr(8);
                for (;;) {
                    size_t index{}, comma = list.find(',');
                    if (!Position::number(list.substr(0, comma), index) || index > max_paths ||
                        !failures.indices.insert(index).second) return false;
                    if (comma == list.npos) break;
                    list.remove_prefix(comma + 1);
                }
            }
            else if (auto key = arg.substr(0, arg.find('=')); key == "--state" || key == "--resume" ||
                     key == "--review-state" || key == "--discard" || key == "--report" ||
                     key == "--review-report" || key == "--retry-report") {
                if (state || resume || review_state || discard || failures.name) return false;
                if (key == arg && ++i == argc) return false;
                const char *path = key == arg ? argv[i] : argv[i] + key.size() + 1;
                if (!*path || !strcmp(path, "-")) return false;
                if (key == "--state") state = path;
                else if (key == "--resume") resume = path;
                else if (key == "--review-state") review_state = path;
                else if (key == "--discard") discard = path;
                else {
                    failures.name = path;
                    failures.retry = key == "--retry-report";
                    failures.inspect = key == "--review-report";
                }
            }
            else if (arg == "--remember" && !remember) remember = true;
            else if (mode != Mode::Open) return false;
            else if (arg == "--print0") mode = Mode::Print0;
            else if (arg == "--list") mode = Mode::List;
            else if (arg == "--query") mode = Mode::Query;
            else if (arg == "--reset") mode = Mode::Reset;
            else if (arg == "--choose") mode = Mode::Choose;
            else if (arg == "--app" || arg == "--filter-app" || arg == "--filter-mime" ||
                     arg.find("--filter-app=") == 0 || arg.find("--filter-mime=") == 0) {
                const auto equal = arg.find('=');
                const auto option = arg.substr(0, equal);
                if (equal == arg.npos && ++i == argc) return false;
                id = equal == arg.npos ? std::string_view(argv[i]) : arg.substr(equal + 1);
                if (option == "--filter-mime") {
                    mode = Mode::FilterMime;
                    const auto &types = XdgRegistry::document_types();
                    if (std::find(types.begin(), types.end(), id) == types.end()) {
                        fprintf(stderr, "xdg-open: unsupported MIME type: %s\n", id.c_str());
                        return false;
                    }
                    continue;
                }
                mode = option == "--app" ? Mode::App : Mode::FilterApp;
                if (id.size() >= 8 && id.compare(id.size() - 8, 8, ".desktop") == 0) id.resize(id.size() - 8);
                if (mode == Mode::FilterApp && !XdgRegistry::valid_id(id)) return false;
                if (id.empty() || id.front() == '-' || id.find_first_of("/;\r\n") != id.npos) return false;
            } else return false;
        }
        if (nano_completion >= 0 && (mode != Mode::App || id != "nano" || operands.size() != 1 || files0_from ||
            folder || review || remember || state || resume || review_state || discard || failures.name || remaining0)) return false;
        if (non_interactive && (!grep || review || mode == Mode::Choose || mode == Mode::Print0 || filtering() ||
                                (state && !reveal_positions()) || remaining0))
            return false;
        if (grep) {
            if (base_directory || remember) return false;
            if (!folder && !filtering() && !failures.name && !non_interactive) review = true;
        }
        if (expansion && (!review || !files0_from || clipboard || positioned_list || folder)) return false;
        if (preview && (!reveal_positions() || review || remaining0 || state || failures.name)) return false;
        if (positioned_list && (position.line || position.column ||
                                mode == Mode::List || mode == Mode::Query || mode == Mode::Reset)) return false;
        if (export_base && !export_target()) return false;
        if (export_pending && ((!review_state && !failures.inspect) || apply || replacement || failures.accept)) return false;
        if (!failures.expected_revision.empty() && !failures.retry) return false;
        if (retry_unknown && !resume && !failures.retry && !export_pending) return false;
        bool correction = (review_state && (failures.relocate || replacement)) || (failures.inspect && replacement);
        if (replacement && (!correction || failures.relocate || failures.indices.size() != 1)) return false;
        if (apply && !correction) return false;
        if (failures.relocate && !failures.retry && !failures.inspect && !correction) return false;
        if ((!failures.indices.empty() && !resume && !failures.retry && !correction && !export_pending) ||
            (failures.accept && (resume || failures.indices.empty()))) return false;
        if (failures.name) {
            if (remaining0 || remember || position.line || position.column ||
                (mode != Mode::Open && mode != Mode::App && mode != Mode::Choose)) return false;
            if (failures.retry || failures.inspect)
                return operands.empty() && !files0_from && !base_directory && (!review || failures.retry) && !folder &&
                       (mode == Mode::Open || (failures.retry && mode == Mode::App));
        }
        if (resume || review_state || discard)
            return operands.empty() && !files0_from && !base_directory && !remaining0 && (!review || resume) && !folder &&
                   !remember && !position.line && !position.column && mode == Mode::Open;
        if (state && (remaining0 || (mode != Mode::Open && mode != Mode::Choose && mode != Mode::App))) return false;
        if (base_directory && (!files0_from || clipboard)) return false;
        if (mode == Mode::Print0 && !review) return false;
        if (remaining0 && mode != Mode::Open && mode != Mode::Choose && mode != Mode::App) return false;
        folder_project = folder && review && files0_from && !clipboard && !positioned_list && !failures.name;
        if (review || filtering()) {
            if ((folder && !szponter_selection()) || remember || position.line || position.column ||
                (review && (filtering() || mode == Mode::List || mode == Mode::Query || mode == Mode::Reset))) return false;
        }
        if (review || filtering() || remaining0 || state || failures.name) {
            size_t remaining = max_bytes;
            for (const auto &arg : operands) {
                if (failures.name && arg.empty()) return false;
                if (operands.size() > max_paths || arg.size() >= remaining) {
                    fputs("xdg-open: collection exceeds 4096 paths or 512 KiB\n", stderr);
                    return false;
                }
                remaining -= arg.size() + 1;
            }
        }
        if (folder && (position.line || position.column || remember || mode != Mode::Open)) {
            fputs("xdg-open: --show-in-folder cannot be combined with a single position or application association options\n", stderr);
            return false;
        }
        if (position.line || position.column) {
            if (!position.line) return invalid_position();
            if (!position.column) position.column = 1;
            if (operands.size() != 1 || mode == Mode::List || mode == Mode::Query || mode == Mode::Reset) {
                fputs("xdg-open: a position requires opening exactly one document\n", stderr);
                return false;
            }
        }
        if (files0_from && !operands.empty()) {
            fputs("xdg-open: collection input cannot be combined with path arguments\n", stderr);
            return false;
        }
        return (files0_from || !operands.empty()) && (!remember || mode == Mode::Choose || mode == Mode::App);
    }

    bool manifest_current() const {
        if (!manifest_version) return true; // Streams have no persistent source to reopen.
        file_version_t now{};
        char resolved[PATH_MAX];
        bool ok = !strcmp(files0_from, "-") ? !fversion(STDIN_FILENO, &now) :
                  realpath(files0_from, resolved) && !szpont_lversion(resolved, &now);
        if (ok && DocumentLaunch::same_object(*manifest_version, now) && manifest_version->changes == now.changes)
            return true;
        fputs("xdg-open: input manifest changed; repeat the review\n", stderr);
        return false;
    }

    bool read_paths(int fd) {
        if (export_selected || expansion || folder_project || (state && !folder)) {
            struct stat st{};
            if (fstat(fd, &st) || (S_ISREG(st.st_mode) && fversion(fd, &manifest_version.emplace()))) {
                perror("xdg-open: cannot check input manifest");
                return false;
            }
        }
        if (remaining0) {
            struct stat st{};
            file_version_t input{};
            if (fstat(fd, &st) || (S_ISREG(st.st_mode) && fversion(fd, &input))) {
                perror("xdg-open: --remaining0: cannot check input list");
                return false;
            }
            if (report.aliases(input)) {
                fputs("xdg-open: --remaining0 would overwrite the input list\n", stderr);
                return false;
            }
        }
        if (grep) {
            if (!grep->read_report(fd, max_bytes, max_paths)) {
                if (grep->record_number)
                    fprintf(stderr, "xdg-open: invalid or incomplete SZGREP1 record %zu (limit 4096); no documents opened\n",
                            grep->record_number);
                else fputs("xdg-open: unreadable SZGREP1 report, invalid header or input exceeds 512 KiB; no documents opened\n", stderr);
                return false;
            }
            grep->index();
            if (failures.name) failures.matches = grep->bytes;
            for (size_t i : grep->hits) {
                const auto &r = grep->records[i];
                operands.emplace_back(r.path);
                if (failures.name) failures.items.emplace_back().position = r.position;
                else positions.push_back(r.position);
                position_records.push_back(operands.back() + '\0' + std::to_string(r.position.line) + '\0' +
                                           std::to_string(r.position.column));
            }
            return true;
        }
        size_t total = 0;
        const bool preserve = positioned_list && ((mode == Mode::Print0 && !export_selected) || filtering() || remaining0);
        constexpr auto magic = DocumentLaunch::position_header;
        size_t header = 0;
        char buffer[8192];
        std::string path, field;
        Position location;
        auto fail = [&](const char *reason) {
            fprintf(stderr, "xdg-open: --%s=%s: record %zu: %s\n", positioned_list ? "positions0-from" : "files0-from",
                    files0_from, operands.size() + 1, reason);
            return false;
        };
        for (;;) {
            ssize_t n = read(fd, buffer, sizeof(buffer));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return fail(strerror(errno));
            if (!n) return (path.empty() && field.empty() && (!header || (header == magic.size() && !operands.empty()))) ||
                           fail(positioned_list ? "incomplete position record" : "missing final NUL");
            for (ssize_t i = 0; i < n; ++i) {
                if (++total > max_bytes) return fail("input exceeds 512 KiB");
                if (positioned_list && ((total == 1 && !buffer[i]) || (header && header < magic.size()))) {
                    if (buffer[i] != magic[header++]) return fail("invalid SZPOS1 header");
                    if (header == magic.size()) failures.versioned = true;
                    continue;
                }
                if (operands.size() == max_paths) return fail("more than 4096 paths");
                if (buffer[i]) {
                    if (path.empty() && field.size() == PATH_MAX - 1) return fail("path too long");
                    if (location.column && field.size() == Position::metadata_limit) return fail("oversized SZPOS1 metadata");
                    field += buffer[i];
                    continue;
                }
                // Commit only complete records, even when a field spans reads.
                if (path.empty()) {
                    if (field.empty()) return fail("empty path");
                    path.swap(field);
                    if (base_directory && (!failures.name || expansion) && !root.valid_record(path)) return fail("invalid relative collection path");
                    if (positioned_list) continue;
                } else if (!location.line) {
                    if (!Position::number(field, location.line)) return fail("invalid or out-of-range line");
                    location.line_field.swap(field);
                    continue;
                } else {
                    if (!location.column) {
                        if (!Position::number(field, location.column)) return fail("invalid or out-of-range column");
                        location.column_field.swap(field);
                        if (failures.versioned) continue;
                    } else {
                        if (!location.parse_metadata(field)) return fail("invalid SZPOS1 encoding or version");
                        field.clear();
                    }
                    if (preserve) {
                        auto &raw = position_records.emplace_back(path + '\0' + location.line_field + '\0' + location.column_field);
                        if (failures.versioned) raw.append(1, '\0').append(location.metadata);
                    }
                    if (failures.name) failures.items.emplace_back().position = location;
                    else positions.push_back(location);
                    location = {};
                }
                operands.push_back(std::move(path));
                path.clear();
            }
        }
    }

    bool load_paths() {
        if (clipboard) return clipboard->load(operands, max_paths, max_bytes);
        if (expansion && !pin_project()) return false;
        if (!load_manifest()) return false;
        if (!expansion) return true;
        expansion->sources.swap(operands);
        return expand_paths();
    }

    bool expand_paths() {
        return manifest_current() && expansion->base_guard->current() &&
               expansion->scan(root, base_directory, operands, max_paths, max_bytes);
    }

    bool pin_project() {
        auto &guard = expansion->base_guard.emplace();
        if (root.current() && guard.prepare(base_directory ? base_directory : ".", true) &&
            DocumentLaunch::same_object(guard.version(), root.version())) return true;
        fputs("xdg-open: expansion requires a direct, stable base directory\n", stderr);
        return false;
    }

    bool project_current() const {
        if (!expansion) return true;
        if (manifest_current() && root.current() && expansion->current()) return true;
        fputs("xdg-open: project changed; repeat the review\n", stderr);
        return false;
    }

    bool load_manifest() {
        if (!strcmp(files0_from, "-")) return read_paths(STDIN_FILENO);
        int fd;
        do fd = open(files0_from, O_RDONLY | O_CLOEXEC | O_NOCTTY);
        while (fd < 0 && errno == EINTR);
        if (fd < 0) {
            fprintf(stderr, "xdg-open: %s: %s\n", files0_from, strerror(errno));
            return false;
        }
        bool ok = read_paths(fd);
        if (close(fd) < 0 && ok) {
            fprintf(stderr, "xdg-open: %s: %s\n", files0_from, strerror(errno));
            return false;
        }
        return ok;
    }

    static bool invalid_position() {
        fputs("xdg-open: expected one positive decimal line and an optional positive decimal column\n", stderr);
        return false;
    }
};

struct OpenDocument : Document {
    const OpenDirectoryExpansion::Entry *expanded{};
    const std::string *origin{};
    size_t source_number{};
    GrepMatchReview *grep{};
    size_t grep_index{}; // Journal selection compacts input_index, never the source hits.
    std::string source_mime;
    const OpenCollectionRoot *root{};
    const std::string *mapped_record{};
    bool check_access{};
    Position position;
    size_t input_index{};
    bool selected{};
    bool project_entry{};
    bool workspace() const { return project_entry && source_mime == "inode/directory"; }
    const file_version_t &target_version() const { return workspace() ? version : directory; }
    const std::string &target_path() const { return workspace() ? path : parent; }
    explicit OpenDocument(Position location) : Document("xdg-open"), position(location) {}

    const std::string &output_record(const Options &options) const {
        if (options.positioned_list) return options.position_records[input_index];
        return options.files0_from ? options.operands[input_index] : operand;
    }

    bool valid_position_type() const {
        const auto &type = folder ? source_mime : mime;
        return !position.line || type == "text/plain" || XdgRegistry::document_parent(type) == "text/plain";
    }

    void reveal() {
        source_mime = mime;
        folder = true;
        mime = "inode/directory";
    }

    bool probe(std::string &type) const {
        if (!position.matches(version)) return fail("SZPOS1 document changed; review a fresh position list");
        if (!Document::probe(type)) return false;
        if (!type.empty() || position.encoding.empty()) return true;
        struct stat st{};
        if (lstat(path.c_str(), &st) || !S_ISREG(st.st_mode) || !current()) return false;
        // The bounded MIME probe cannot recognize BOM-less UTF-16 or
        // extensionless legacy text. An explicit interpretation is bound
        // to a checked snapshot; retain any concrete text association.
        auto name = path.substr(path.rfind('/') + 1);
        auto named = XdgRegistry::document_type(name, "");
        if (named == "text/plain" || XdgRegistry::document_parent(named) == "text/plain") type = named;
        else if (named.empty() && (name.size() < 8 || strcasecmp(name.c_str() + name.size() - 8, ".desktop")))
            type = "text/plain";
        return true;
    }

    bool base_current() const {
        return !root || root->current() || fail("collection base directory changed");
    }

    bool current() const {
        if (!position.matches(version)) return fail("stale SZPOS1 position");
        if (workspace()) {
            // A new sibling (including --state) can change a directory's
            // contents without replacing the workspace approved by the user.
            char resolved[PATH_MAX];
            struct stat st{};
            file_version_t dir{}, outer{};
            return base_current() && ((realpath(operand.c_str(), resolved) && path == resolved &&
                !lstat(path.c_str(), &st) && S_ISDIR(st.st_mode) && !access(path.c_str(), R_OK | X_OK) &&
                !szpont_lversion(parent.c_str(), &outer) && DocumentLaunch::same_object(directory, outer) &&
                !szpont_lversion(path.c_str(), &dir) && DocumentLaunch::same_object(version, dir)) ||
                fail("workspace changed or inaccessible"));
        }
        if (expanded && !expanded->current(false)) return fail("expanded document changed");
        if (mapped_record && !root->matches(*mapped_record, path, directory, version))
            return fail("relocated document changed");
        return base_current() && Document::current() &&
               (!project_entry || !access(parent.c_str(), R_OK | X_OK) || fail(strerror(errno))) &&
               (!check_access || !access(path.c_str(), R_OK) || fail(strerror(errno)));
    }

    bool match_current() const {
        if (!grep) return true;
        if (!current()) return false;
        // Individually repaired hits from one original path may now refer
        // to distinct files. Never reuse another candidate's scan.
        auto &source = grep->source(grep->records[grep->hits[grep_index]]);
        if (source.checked && (!DocumentLaunch::same_object(source.version, version) ||
                               source.version.changes != version.changes)) source.checked = false;
        return grep->verify(grep_index, *this);
    }

    bool recheck_type() const {
        if (workspace()) return current();
        if (!match_current()) return fail("stale grep match");
        std::string type;
        if (folder && (position.line || project_entry)) {
            // Document::probe treats folder requests as directories. Probe
            // the guarded file itself, including any saved grep encoding.
            auto source = *this;
            source.folder = false;
            return current() && source.probe(type) && (type == source_mime || fail("document type changed"));
        }
        return (mapped_record || expanded ? current() : base_current()) && probe(type) && (type == mime || fail("document type changed"));
    }

    bool prepare_collection(const OpenCollectionRoot &base, const std::string &record) {
        root = &base;
        operand = base.join(record);
        // Check containment before MIME detection reads any bytes. Keep the
        // joined operand for Document::current() to re-resolve on every retry.
        char resolved[PATH_MAX];
        if (!base_current()) return false;
        if (!realpath(operand.c_str(), resolved)) return fail(strerror(errno));
        path = resolved;
        if (!base.contains(path)) return fail("path escapes collection base directory");
        auto slash = path.rfind('/');
        parent = path.substr(0, slash ? slash : 1);
        if (szpont_lversion(parent.c_str(), &directory) || szpont_lversion(path.c_str(), &version))
            return fail(strerror(errno));
        if (!base_current() || !probe(mime) || !base_current()) return false;
        return !mime.empty() || fail("unsupported or unreadable document");
    }

    bool prepare_path(const std::string &arg, const Options &options, const OpenCollectionRoot *collection) {
        if (options.expansion) {
            expanded = &options.expansion->documents[input_index];
            origin = &options.expansion->sources[expanded->source];
            source_number = expanded->source + 1;
            root = expanded->root;
            path = expanded->path;
            operand = root->join(expanded->relative);
            parent = path.substr(0, std::max<size_t>(1, path.rfind('/')));
            directory = expanded->parent;
            version = expanded->file;
            check_access = true;
            if (!expanded->current() || !probe(mime) || !current()) return false;
            source_mime = mime;
            return (!mime.empty() && mime != "inode/directory") || fail("unsupported or unreadable document");
        }
        const bool mapped = options.failures.relocate ||
            (options.failures.created && !options.failures.items[input_index].mapped.empty());
        if (!mapped && (options.grep || (!position.metadata.empty() && !options.base_directory))) {
            // Use the encoding-aware probe even for unrooted literal names.
            operand = arg;
            if (arg.front() != '/' && options.failures.name) {
                root = collection;
                operand = root->join(arg);
            } else if (arg.front() != '/' && options.export_selected) {
                char cwd[PATH_MAX];
                if (!getcwd(cwd, sizeof(cwd))) return fail(strerror(errno));
                operand = std::string(cwd) + (strcmp(cwd, "/") ? "/" : "") + arg;
            }
            char resolved[PATH_MAX];
            if (!realpath(operand.c_str(), resolved)) return fail(strerror(errno));
            path = resolved;
            parent = path.substr(0, std::max<size_t>(1, path.rfind('/')));
            check_access = true;
            if (szpont_lversion(parent.c_str(), &directory) || szpont_lversion(path.c_str(), &version) ||
                !probe(mime) || mime.empty() || !current()) return false;
            source_mime = mime;
            return true;
        }
        check_access = options.failures.name || options.folder_project;
        if (mapped) {
            root = collection;
            mapped_record = &arg;
            if (!root->snapshot(arg, path, directory, version, &operand)) {
                int error = errno;
                fail(strerror(error));
                errno = error;
                return false;
            }
            parent = path.substr(0, std::max<size_t>(1, path.rfind('/')));
            if (!probe(mime) || !current()) return false;
            if (mime.empty()) return fail("unsupported or unreadable document");
        } else if (options.base_directory) {
            if (!collection->valid_record(arg)) return fail("invalid relative collection path");
            if (!prepare_collection(*collection, arg)) return false;
        }
        else if (options.failures.name) {
            // Preserve URI parsing for argv, but never interpret literal list entries as URIs.
            const auto colon = arg.find(':');
            bool uri = !options.failures.literal && colon != arg.npos && colon &&
                isalpha(static_cast<unsigned char>(arg.front())) &&
                arg.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789+-.") == colon;
            if (!uri && arg.front() != '/') root = &options.root;
            if (!prepare(root ? root->join(arg).c_str() : arg.c_str())) return false;
        }
        // Protect literal names from URI decoding without changing the input record.
        else if (options.files0_from && arg.find(':') < arg.find('/')) {
            if (!prepare(("./" + arg).c_str())) return false;
        } else if (!prepare(arg.c_str())) return false;
        // Freeze relative spellings before prompting. Keep symlink components
        // visible to the strict export-root walk, rather than using realpath.
        if (options.export_selected && !operand.empty() && operand.front() != '/') {
            char cwd[PATH_MAX];
            if (!getcwd(cwd, sizeof(cwd))) return fail(strerror(errno));
            operand = std::string(cwd) + (strcmp(cwd, "/") ? "/" : "") + (options.files0_from ? arg : operand);
            if (!current()) return false;
        }
        if (options.failures.name) source_mime = mime;
        if (options.folder_project) {
            project_entry = true;
            source_mime = mime;
            if (!workspace()) reveal();
            return current();
        }
        if (!options.folder || options.positioned_list) return true;
        if (mime == "inode/directory") return fail("--show-in-folder requires a regular document");
        folder = true;
        mime = "inode/directory";
        return true;
    }

    bool prepare_approved(const DocumentLaunch::File &file, bool containing_folder) {
        approved = true;
        folder = containing_folder;
        operand = path = file.path;
        if (path.empty() || path.back() == '/' || path.size() >= 256) return fail("invalid approved path");
        auto slash = path.rfind('/');
        // A root-level document has '/' as its parent too.
        parent = path.substr(0, slash ? slash : 1);
        version = file.version;
        directory = file.parent;
        // probe() compares the canonical path and these approved versions.
        return probe(mime) && (!mime.empty() || fail("unsupported or unreadable document"));
    }
};

struct Handler {
    XdgApp app;
    bool pinned{};
    static bool reveals(const XdgApp &app) {
        return !app.terminal && app.id == "szponter" && app.exec == "/usr/bin/szponter %F";
    }
    std::vector<XdgApp> candidates;
    size_t count{};
    bool selected{};

    // Include every field that can change Exec expansion or the launch context
    // if the desktop entry is replaced between MIME lookups.
    static auto key(const XdgApp &app) {
        return std::tie(app.id, app.desktop_file, app.application_dir, app.exec, app.name, app.icon,
                        app.path, app.try_exec, app.terminal, app.startup_class);
    }
};

std::string printable(std::string text) {
    for (char &c : text) if (static_cast<unsigned char>(c) < 32 || c == 127) c = '?';
    return text;
}

int answer(int tty, char (&line)[32]) {
    size_t n = 0;
    bool invalid = false;
    for (;;) {
        char c;
        ssize_t got = read(tty, &c, 1);
        if (!got || (got < 0 && errno == EINTR)) return Cancelled;
        if (got < 0) { perror("xdg-open: /dev/tty"); return AssociationError; }
        if (c == '\n' || c == '\r') break;
        if (!c || n == sizeof(line) - 1) invalid = true;
        else line[n++] = c;
    }
    line[n] = 0;
    if (invalid) { line[0] = 0; return 0; } // Re-prompt after draining the entire line.
    if (!n || !strcmp(line, "q") || !strcmp(line, "Q") || !strcmp(line, "0")) return Cancelled;
    return 0;
}

int choose(int tty, const std::string &mime, Handler &handler) {
    if (dprintf(tty, "%s (%zu documents)\n", mime.c_str(), handler.count) < 0) return AssociationError;
    const auto &apps = handler.candidates;
    for (size_t i = 0; i < apps.size(); ++i) {
        const auto &app = apps[i];
        if (dprintf(tty, " %c %zu. %s [%s]%s\n", i ? ' ' : '*', i + 1, printable(app.name).c_str(),
                    printable(app.id).c_str(), app.terminal ? " (terminal)" : "") < 0) return AssociationError;
    }
    for (;;) {
        if (dprintf(tty, "Choose 1-%zu (0, q or Enter to cancel): ", apps.size()) < 0) return AssociationError;
        char line[32];
        if (int error = answer(tty, line)) return error;
        char *end;
        errno = 0;
        auto number = strtoul(line, &end, 10);
        if (!errno && !*end && line[0] >= '0' && line[0] <= '9' && number && number <= apps.size()) {
            handler.app = apps[number - 1];
            return 0;
        }
    }
}

struct Review {
    int tty{-1};
    bool resuming{};
    size_t errors{}, duplicates{}, missing{};
    int failure{};
    std::set<std::string> paths;

    ~Review() { if (tty >= 0) close(tty); }

    bool connect() {
        tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (tty >= 0 && isatty(tty)) return true;
        perror("xdg-open: --review requires a controlling terminal");
        return false;
    }

    int review_branches(Options &options) {
        const auto &project = *options.expansion;
        while (!project.issues.empty()) {
            for (const auto &issue : project.issues)
                if (dprintf(tty, "files0 #%zu (%s): skipped %s: %s\n", issue.source + 1,
                            printable(project.sources[issue.source]).c_str(), printable(issue.record).c_str(),
                            strerror(issue.error)) < 0) return AssociationError;
            char line[32];
            do {
                if (dprintf(tty, "Incomplete project: [r]escan, [c]ontinue with verified files, [q] cancel: ") < 0)
                    return AssociationError;
                if (int error = answer(tty, line)) return error;
            } while (strcmp(line, "r") && strcmp(line, "c"));
            if (*line == 'c') {
                errors = project.issues.size();
                failure = DocumentError;
                break;
            }
            if (!options.pin_project() || !options.expand_paths()) return DocumentError;
        }
        duplicates = project.duplicates;
        return options.project_current() ? 0 : int(Conflict);
    }

    int inspect(const std::string &mime, std::vector<OpenDocument> &documents, bool print0,
                bool individual, std::string_view filter, bool &matched) const {
        for (auto &doc : documents) {
            if (doc.mime != mime) continue;
            auto label = printable(doc.path);
            if (doc.origin)
                label = "#" + std::to_string(doc.input_index + 1) + "  " + label + "  [files0 #" +
                        std::to_string(doc.source_number) + ": " + printable(*doc.origin) + "]";
            if (doc.position.line)
                label = "#" + std::to_string(doc.input_index + 1) + " +" + std::to_string(doc.position.line) +
                        ":" + std::to_string(doc.position.column) + "  " + label;
            else if (doc.project_entry) {
                label = "#" + std::to_string(doc.input_index + 1) + (doc.workspace() ? "  workspace: " : "  select: ") + label;
                if (!doc.workspace()) label += "  [" + printable(doc.source_mime) + "]";
            } else if (resuming && !doc.origin) label = "#" + std::to_string(doc.input_index + 1) + "  " + label;
            if (!doc.position.metadata.empty()) label += doc.position.encoding.empty() ? " [auto]" : " [" + doc.position.encoding + "]";
            if (doc.grep ? !doc.grep->inspect(doc.grep_index, filter, label) : label.find(filter) == std::string::npos)
                continue;
            matched = true;
            if (!individual) {
                if (dprintf(tty, "  %s\n", label.c_str()) < 0) return AssociationError;
                continue;
            }
            for (;;) {
                if (dprintf(tty, "%s %s? [y]es/[n]o/[q] cancel all: ", print0 ? "Export" : "Open", label.c_str()) < 0)
                    return AssociationError;
                char line[32];
                if (int error = answer(tty, line)) return error;
                if (!strcmp(line, "y") || !strcmp(line, "Y")) { doc.selected = true; break; }
                if (!strcmp(line, "n") || !strcmp(line, "N")) break;
            }
        }
        if (!matched && dprintf(tty, "No matching records.\n") < 0) return AssociationError;
        return 0;
    }

    int confirm(const std::vector<std::string> &types, std::map<std::string, Handler> &handlers,
                std::vector<OpenDocument> &documents, bool print0) const {
        if (print0) {
            if (dprintf(tty, "Review: %zu documents ready for export, %zu recognition errors, %zu duplicate paths\n",
                        documents.size(), errors, duplicates) < 0) return AssociationError;
        } else if (dprintf(tty, "Review: %zu documents ready, %zu recognition errors, %zu duplicate paths, "
                         "%zu documents without a usable association\n",
                    documents.size() - missing, errors, duplicates, missing) < 0) return AssociationError;
        // One resolved handler per concrete MIME type, even when multiple types
        // will later share the same multi-document Exec invocation.
        for (const auto &mime : types) {
            const auto &group = handlers.at(mime);
            if (!documents.empty() && (documents.front().origin || documents.front().project_entry)) {
                if (dprintf(tty, "%s -> %s\n", mime.c_str(), print0 ? "files0" :
                            group.count ? printable(group.app.id).c_str() : "no handler") < 0) return AssociationError;
                bool matched = false;
                if (int error = inspect(mime, documents, print0, false, {}, matched)) return error;
                continue;
            }
            if (!group.count) continue;
            if (print0) {
                if (dprintf(tty, "  %zu  %s\n", group.count, mime.c_str()) < 0) return AssociationError;
                continue;
            }
            if (dprintf(tty, "  %zu  %s -> %s [%s]%s\n", group.count, mime.c_str(),
                        printable(group.app.name).c_str(), printable(group.app.id).c_str(),
                        group.app.terminal ? " (terminal)" : "") < 0) return AssociationError;
        }
        for (const auto &mime : types) {
            auto &group = handlers.at(mime);
            if (!group.count) continue;
            for (;;) {
                if (print0) {
                    if (dprintf(tty, "Export %zu %s? [y]es/[n]o/[l]ist/[i]ndividual/[q] cancel all: ",
                                group.count, mime.c_str()) < 0) return AssociationError;
                } else if (dprintf(tty, "Open %zu %s with %s? [y]es/[n]o/[l]ist/[i]ndividual/[q] cancel all: ",
                            group.count, mime.c_str(), printable(group.app.id).c_str()) < 0) return AssociationError;
                char line[32];
                if (int error = answer(tty, line)) return error;
                if (!strcmp(line, "y") || !strcmp(line, "Y")) { group.selected = true; break; }
                if (!strcmp(line, "n") || !strcmp(line, "N")) break;
                const bool individual = line[0] == 'i' || line[0] == 'I';
                if (individual || line[0] == 'l' || line[0] == 'L') {
                    if (line[1] && (line[1] != ' ' || !line[2])) continue;
                    bool matched = false;
                    if (int error = inspect(mime, documents, print0, individual, line[1] ? line + 2 : "", matched))
                        return error;
                    if (individual && matched) break;
                }
            }
        }
        return 0;
    }
};

struct Batch {
    const Handler *handler;
    std::vector<OpenDocument> documents;
    size_t handed_off{};
    bool rejected{};

    // Retain all hits as guards and for --remaining0. Only the outgoing
    // selection collapses repeated names within this verified directory.
    std::vector<DocumentLaunch::File> selection(size_t start, size_t count) const {
        std::vector<DocumentLaunch::File> files;
        std::set<std::string_view> names;
        for (size_t i = start; i < start + count; ++i) {
            const auto &doc = documents[i];
            if (doc.workspace()) continue;
            auto leaf = std::string_view(doc.path).substr(doc.path.rfind('/') + 1);
            if (names.insert(leaf).second) files.push_back({doc.path, doc.version, doc.directory});
        }
        return files;
    }

    pid_t hand_off(size_t start, size_t count, const std::vector<DocumentLaunch::File> &files,
                   const std::string &terminal, int completion) const {
        const auto &app = handler->app;
        if ((!documents[start].folder && !documents[start].workspace()) || !Handler::reveals(app))
            return app.launch_documents(files, terminal, {}, XdgApp::LaunchMode::Detached, completion);

        auto selected = selection(start, count);
        std::vector<std::string> args;
        if (selected.empty()) {
            // DirectoryRequest only accepts '/' in selection mode. The root
            // itself has no replaceable path components.
            if (files.front().path == "/")
                return app.launch_documents(files, terminal, {}, XdgApp::LaunchMode::Detached, completion);
            args = {DocumentLaunch::file_manager, DocumentLaunch::directory, files.front().path};
            if (!DocumentLaunch::attach(args, files)) return -1;
            return XdgApp::launch_command(std::move(args), app.path, XdgApp::LaunchMode::Detached);
        }
        int fd = Szponter::RevealSelection::prepare(files.front(), selected, args);
        if (fd < 0) return -1;
        auto pid = XdgApp::launch_command(std::move(args), app.path, XdgApp::LaunchMode::Detached);
        int error = errno;
        close(fd);
        errno = error;
        return pid;
    }

    int validate(size_t start, size_t count, Mode mode, std::vector<DocumentLaunch::File> *files = nullptr,
                 size_t *rejected = nullptr) const {
        auto invalid = [&](size_t i) {
            if (rejected) *rejected = i;
            const auto &doc = documents[i];
            if (doc.folder && doc.position.line)
                fprintf(stderr, "xdg-open: stale selection at record %zu: %s\n", doc.input_index + 1, printable(doc.path).c_str());
            return documents[i].invalid();
        };
        std::set<std::string> types;
        for (size_t i = start; i < start + count; ++i) {
            const auto &doc = documents[i];
            if (!doc.recheck_type()) return invalid(i);
            types.insert(doc.mime);
            if (files && (doc.folder || doc.workspace())) {
                // A folder batch has one Exec operand but every document is a guard.
                if (i != start) continue;
                if (doc.workspace()) {
                    files->push_back({doc.path, doc.version, doc.directory});
                    continue;
                }
                auto grandparent = doc.parent.substr(0, doc.parent.rfind('/'));
                file_version_t outer{};
                if (szpont_lversion(grandparent.empty() ? "/" : grandparent.c_str(), &outer)) {
                    doc.fail(strerror(errno));
                    return doc.invalid();
                }
                files->push_back({doc.parent, doc.directory, outer});
            } else if (files) {
                files->push_back({doc.path, doc.version, doc.directory, doc.position.line, doc.position.column,
                                  doc.position.encoding, !doc.position.metadata.empty()});
            }
        }
        // A shared %F/%U entry must still be eligible for every type in this exec.
        for (const auto &mime : types) {
            if (mode == Mode::Reset) break;
            std::vector<XdgApp> apps;
            XdgRegistry::Version version;
            const bool reveal = documents[start].project_entry || (documents[start].folder && documents[start].position.line);
            if (int error = resolve("xdg-open", mime, apps, mode == Mode::Open && !reveal && !handler->pinned, version)) return error;
            if (std::none_of(apps.begin(), apps.end(), [&](const auto &app) {
                return Handler::key(app) == Handler::key(handler->app);
            })) {
                fprintf(stderr, "xdg-open: application %s changed or unavailable for %s\n",
                        handler->app.id.c_str(), mime.c_str());
                return Conflict;
            }
        }
        // Probing later operands can take time. Check earlier versions again.
        for (size_t i = start; i < start + count; ++i)
            if (!documents[i].current()) return invalid(i);
        return 0;
    }
};

// Group by parent identity in first-seen order. Keep every input index for
// receipts; only Batch::selection collapses repeated names at hand-off.
struct FolderGroups {
    std::map<std::tuple<unsigned long, unsigned long, unsigned long>, size_t> indices;

    void add(std::vector<Batch> &batches, const Handler *handler, OpenDocument &&doc) {
        const auto &dir = doc.target_version();
        auto [entry, fresh] = indices.emplace(std::make_tuple(dir.filesystem, dir.inode, dir.generation), batches.size());
        if (fresh) batches.push_back({handler, {}});
        batches[entry->second].documents.push_back(std::move(doc));
    }
};

// Both initial selection and journal relocation can expand relative names
// beyond the byte budget. Start a new run before recording its intent.
bool fit_position(OpenPositionBatch &budget, const OpenDocument &doc, bool &split) {
    auto add = [&] { return budget.add(doc.path, doc.version, doc.position.line, doc.position.column,
                                       doc.position.encoding, nullptr, !doc.position.metadata.empty()); };
    if (split) budget = {};
    if (add()) return true;
    if (!split && errno == E2BIG) {
        split = true;
        budget = {};
        if (add()) return true;
    }
    fprintf(stderr, "xdg-open: cannot include position #%zu for %s in SzpontEdit input: %s\n",
            doc.input_index + 1, printable(doc.path).c_str(), strerror(errno));
    return false;
}

#include "OpenEncodingReview.hpp"
#include "OpenDispatchReview.hpp"
#include "OpenDispatchAssociationReview.hpp"
#include "OpenDispatchRelocation.hpp"
#include "OpenPendingExport.hpp"

int finish(Options &options, const std::vector<Batch> &batches, size_t launched, int status) {
    auto &report = options.failures;
    if (report.name) {
        for (const auto &batch : batches) {
            for (size_t i = batch.handed_off; i < batch.documents.size(); ++i) {
                const auto &doc = batch.documents[i];
                auto index = doc.input_index;
                if (doc.root && !doc.root->current()) report.mark(index, report.BaseChanged);
                else if (!doc.current()) report.mark(index, report.issue(errno, report.Changed));
            }
        }
        if (!report.checkpoint(options.operands)) return launched ? PartialLaunch : DocumentError;
        return status;
    }
    if (!options.remaining0) return status;
    auto changed_base = [&] {
        fprintf(stderr, "xdg-open: collection base changed; retry report not saved; %zu groups already launched\n", launched);
        return status ? status : DocumentError;
    };
    if (!options.root.current()) return changed_base();
    // Only selected documents entered the batches. Each successful exec owns
    // its entire prefix, including every guard behind a single folder argument.
    std::vector<const OpenDocument *> pending(options.operands.size());
    for (const auto &batch : batches)
        for (size_t i = batch.handed_off; i < batch.documents.size(); ++i) {
            const auto &doc = batch.documents[i];
            pending[doc.input_index] = &doc;
        }
    std::string bytes;
    size_t count = 0;
    size_t next_issue = 0;
    for (size_t i = 0; i <= pending.size(); ++i) {
        if (options.expansion) {
            const auto &issues = options.expansion->issues;
            while (next_issue < issues.size() && issues[next_issue].before == i) {
                const auto &issue = issues[next_issue++];
                if (!issue.retryable()) continue;
                bytes.append(issue.record).push_back('\0');
                ++count;
            }
        }
        if (i == pending.size()) break;
        if (report.versioned) {
            if (!options.pending_positions.count(i)) continue;
            if (!count++) bytes.append(DocumentLaunch::position_header);
            bytes.append(options.position_records[i]).push_back('\0');
            continue;
        }
        const auto *doc = pending[i];
        if (!doc) continue;
        // A path-only retry must not silently approve a replacement document.
        if (!doc->current()) {
            fprintf(stderr, "xdg-open: --remaining0: omitting stale document: %s\n", printable(doc->path).c_str());
            continue;
        }
        bytes.append(doc->output_record(options)).push_back('\0');
        ++count;
    }
    const char *stage;
    if (!options.root.current()) return changed_base();
    if (int error = options.report.save(bytes, stage)) {
        fprintf(stderr, "xdg-open: --remaining0=%s: %s: %s; %zu groups already launched; "
                        "do not retry from an unverified report\n",
                printable(options.remaining0).c_str(), stage, strerror(error), launched);
        return status ? status : DocumentError;
    }
    if (status) fprintf(stderr, "xdg-open: --remaining0=%s: saved %zu pending records; %zu groups already launched\n",
                        printable(options.remaining0).c_str(), count, launched);
    return status;
}

int emit_paths(const Options &options, const std::vector<OpenDocument> &documents,
               const std::map<std::string, Handler> &handlers, const XdgRegistry::Versions &versions) {
    // Filters depend on non-matches too. Manual approval only binds selected
    // documents, in first-occurrence order rather than MIME prompt order.
    std::vector<std::string_view> output;
    auto selected = [&](const OpenDocument &doc) {
        return options.mode != Mode::Print0 || doc.selected || handlers.at(doc.mime).selected;
    };
    for (const auto &doc : documents) {
        if (!selected(doc)) continue;
        if (!doc.recheck_type()) return doc.invalid();
        if (options.mode == Mode::FilterMime && doc.mime != options.id) continue;
        if (options.mode == Mode::FilterApp && handlers.at(doc.mime).app.id != options.id) continue;
        const auto &record = doc.output_record(options);
        if (options.mode == Mode::Print0 && !options.positioned_list && record.size() >= PIPE_BUF) {
            doc.fail("path too long for atomic pipe output");
            return DocumentError;
        }
        if (output.empty() && !doc.position.metadata.empty()) output.push_back(DocumentLaunch::position_header);
        output.emplace_back(record.c_str(), record.size() + 1);
    }
    for (const auto &[mime, version] : versions) {
        XdgRegistry::Version current;
        int error;
        auto app = XdgRegistry::read_only_default(mime, current, error);
        if (error) return registry_error("xdg-open", mime, error);
        if (!current.require_profile(version) || !current.same_association(version) ||
            Handler::key(app) != Handler::key(handlers.at(mime).app))
            return registry_error("xdg-open", mime, EAGAIN);
    }
    for (const auto &doc : documents) if (selected(doc) && !doc.current()) return doc.invalid();
    if (output.empty()) return 0;
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("xdg-open: SIGPIPE");
        return DocumentError;
    }
    // Include the final NUL even for records containing embedded separators.
    for (auto record : output) {
        size_t offset = 0, size = record.size();
        while (offset < size) {
            ssize_t n = write(STDOUT_FILENO, record.data() + offset, size - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                if (!n) errno = EIO;
                perror("xdg-open: cannot write paths");
                return DocumentError;
            }
            offset += n;
        }
    }
    return 0;
}

int current_selection(const std::vector<Batch> &batches) {
    for (const auto &batch : batches)
        for (const auto &doc : batch.documents) if (!doc.current()) return doc.invalid();
    return 0;
}

int validate_selection(const std::vector<Batch> &batches, Mode mode) {
    for (const auto &batch : batches)
        if (int error = batch.validate(0, batch.documents.size(), mode)) return error;
    return current_selection(batches);
}

int publish(const std::vector<Batch> &batches, Mode mode, const XdgRegistry::Choices &choices,
            const XdgRegistry::Versions &versions) {
    return MimeHistory::publish("xdg-open", mode == Mode::Reset ? "reset" : "default", choices, versions,
                                [&] { return validate_selection(batches, mode); });
}
int launch(Options &options, std::vector<Batch> &batches, Review &review, Dispatch &dispatch,
           const std::string &terminal, const XdgRegistry::Choices &choices, const XdgRegistry::Versions &versions);
} // namespace

int main(int argc, char **argv) {
    using namespace SzpontDesktop::Collection;
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        fputs(usage, stdout);
        return 0;
    }
    Options options;
    if (!options.parse(argc, argv)) {
        if (DocumentLaunch::present(argc, argv)) {
            fputs("xdg-open: invalid approved document request; select the documents again\n", stderr);
            return DocumentLaunch::stale_result;
        }
        fputs(usage, stderr);
        return Usage;
    }
    if (options.export_base && !options.export_root.prepare(options.export_base, true)) {
        perror("xdg-open: --export-base");
        return DocumentError;
    }
    // Pin the destination directory before blocking on stdin or the terminal.
    // Create the temporary sibling only after a non-empty approval.
    std::optional<PendingExport> reviewed_export;
    if (options.export_selected && !reviewed_export.emplace(options).prepare_destination()) {
        perror("xdg-open: export destination");
        return DocumentError;
    }
    Dispatch dispatch;
    Review review;
    std::vector<Batch> batches;
    if (options.resume || options.review_state || options.discard) {
        const auto terminal = options.discard || options.export_pending ? std::string{} : DesktopConfig::load().terminal;
        if (int error = dispatch.restore(options, batches, review, terminal)) return error;
        if (!options.resume) return 0;
        return launch(options, batches, review, dispatch, terminal, {}, {});
    }
    auto &report = options.failures;
    if (report.name) {
        int result = report.start(options);
        if (!result && options.export_pending) return PendingExport(options).from_report();
        if (result || report.inspect) return result;
    } else if ((options.base_directory || options.expansion) &&
               !options.root.prepare(options.base_directory ? options.base_directory : ".")) {
        perror("xdg-open: --base-directory");
        return DocumentError;
    }
    if (options.remaining0) {
        if (int error = options.report.prepare(options.remaining0)) {
            fprintf(stderr, "xdg-open: --remaining0=%s: unsafe or inaccessible report destination: %s; no groups launched\n",
                    printable(options.remaining0).c_str(), strerror(error));
            return DocumentError;
        }
        // An unreadable branch may conceal the destination itself.
        file_version_t existing{};
        if (options.expansion && (!szpont_lversion(options.remaining0, &existing) || errno != ENOENT)) {
            fputs("xdg-open: project --remaining0 requires a new destination\n", stderr);
            return DocumentError;
        }
    }
    if (options.files0_from) {
        if (!options.load_paths() || !options.manifest_current()) return DocumentError;
        if (options.grep && options.operands.empty() && !options.state && !reviewed_export) return finish(options, {}, 0, 0);
        if (!report.name && !options.root.current()) {
            fputs("xdg-open: collection base changed while reading manifest\n", stderr);
            return DocumentError;
        }
        if (options.operands.empty() && !options.review && !options.state) return finish(options, {}, 0, 0);
    }
    if (options.expansion) {
        if (!review.connect()) return AssociationError;
        if (int error = review.review_branches(options)) return error;
    }
    if (report.name) report.items.resize(options.operands.size());
    auto prompt_error = [&] {
        if (!report.name) return int(AssociationError);
        for (size_t i = 0; i < report.items.size(); ++i)
            if (report.items[i].reason == report.Unsent) report.mark(i, report.Cancel);
        return finish(options, {}, 0, AssociationError);
    };
    if (options.review && review.tty < 0 && !review.connect()) return report.retry ? int(AssociationError) : prompt_error();
    // Pin the receiver that understands the sealed SZPOS1 stream, even if
    // the ordinary text association points at a path-only editor.
    if (report.versioned && !options.folder && options.mode == Mode::Open) {
        options.mode = Mode::App;
        options.id = "szpontedit";
    }
    const auto mode = options.mode;
    const bool persist = options.remember || mode == Mode::Reset;
    std::vector<OpenDocument> documents;
    documents.reserve(options.operands.size());
    std::map<std::string, Handler> handlers;
    std::vector<std::string> types;
    for (size_t i = 0; i < options.operands.size(); ++i) {
        const OpenCollectionRoot *collection = &options.root;
        if (report.name) {
            if (!report.select(i, options.retry_unknown)) {
                if (report.items[i].uncertain && (report.indices.empty() || report.indices.count(i + 1)))
                    review.failure = Conflict;
                continue;
            }
            if (report.retry && (report.rooted || !report.items[i].mapped.empty())) collection = report.retry_root(i);
            else if (!report.base_ok) collection = nullptr;
            else report.identity = collection->version();
            if (!collection || !collection->current()) {
                report.mark(i, report.BaseChanged);
                review.failure = DocumentError;
                ++review.errors;
                continue;
            }
        }
        const Position location = report.name ? report.items[i].position :
                                  options.positioned_list ? options.positions[i] : options.position;
        auto &doc = documents.emplace_back(location);
        doc.input_index = i;
        errno = 0;
        const bool repaired = report.retry && !report.relocate && !report.items[i].replacement.empty();
        const auto &record = repaired ? report.items[i].replacement : options.operands[i];
        bool ready = options.approved.empty() ? doc.prepare_path(record, options, collection) :
                           doc.prepare_approved(options.approved[i], options.folder);
        if (options.clipboard) {
            // Keep the native identity even for a missing source, so report
            // retries cannot silently substitute a new object at the same path.
            auto expected = options.clipboard->version(i);
            if (report.name) report.items[i].file = expected;
            else if (ready && expected.filesystem && (!DocumentLaunch::same_object(expected, doc.version) ||
                                                      expected.changes != doc.version.changes))
                ready = doc.fail("clipboard source changed");
        }
        if (options.remaining0 && options.report.aliases(doc.version)) {
            doc.fail("--remaining0 would overwrite an input document; no groups launched");
            return DocumentError;
        }
        if (report.name) {
            if (doc.version.filesystem && !location.matches(doc.version)) {
                // Never replace the immutable source token with a newly probed
                // revision, even on --accept-changed or a relocated retry.
                report.mark(i, report.Changed);
                ready = false;
            } else if (DocumentLaunch::same_object(report.report_file, doc.version)) {
                report.mark(i, report.Recognition);
                ready = doc.fail("report cannot be opened as an input document");
            } else if (repaired && ready && doc.source_mime != report.items[i].mime) {
                report.mark(i, report.Changed);
                ready = doc.fail("repaired document type changed");
            } else if (doc.mapped_record) ready = report.capture_mapped(i, *collection, doc, ready, errno);
            else ready = report.capture(i, doc, ready, errno);
            if (ready) report.items[i].mime = doc.source_mime;
        }
        if (options.grep) {
            doc.grep = options.grep.get();
            doc.grep_index = i;
            if (!ready || !doc.valid_position_type() || !doc.match_current()) {
                if (ready) report.mark(i, report.Changed);
                std::string label = printable(record);
                if (options.review) doc.grep->inspect(i, {}, label);
                if (dprintf(options.review ? review.tty : STDERR_FILENO,
                            "xdg-open: stale or unreadable grep match #%zu +%zu:%zu: %s\n",
                            i + 1, location.line, location.column, label.c_str()) < 0) return DocumentError;
                ++review.errors;
                review.failure = DocumentError;
                documents.pop_back();
                continue;
            }
        }
        if (options.remaining0 && ready && !options.files0_from && doc.operand.size() >= PATH_MAX) {
            doc.fail("path too long for --remaining0");
            return DocumentError;
        }
        if (options.reveal_positions() && !ready)
            fprintf(stderr, "xdg-open: cannot reveal record %zu: %s\n", i + 1, printable(record).c_str());
        if ((options.review || report.name) && !ready) {
            if (!report.name && !options.root.current()) return DocumentError;
            if (doc.expanded && dprintf(review.tty, "files0 #%zu (%s): ", doc.expanded->source + 1,
                                        printable(*doc.origin).c_str()) < 0) return prompt_error();
            ++review.errors;
            review.failure = DocumentError;
            if (options.review && dprintf(review.tty, "Cannot recognize: %s\n", printable(options.operands[i]).c_str()) < 0)
                return prompt_error();
            documents.pop_back();
            continue;
        }
        if (!ready) return doc.invalid();
        if (options.review && !options.positioned_list && !review.paths.insert(doc.path).second) {
            report.mark(i, report.Duplicate);
            ++review.duplicates;
            if (dprintf(review.tty, "Duplicate, skipping: %s\n", printable(doc.path).c_str()) < 0)
                return prompt_error();
            documents.pop_back();
            continue;
        }
        if (!doc.valid_position_type()) {
            if (options.reveal_positions())
                fprintf(stderr, "xdg-open: record %zu requires a text document: %s\n", i + 1, printable(record).c_str());
            else doc.fail("a position requires a text document");
            if (!report.name && !options.review) return doc.invalid();
            report.mark(i, report.Recognition);
            review.failure = DocumentError;
            ++review.errors;
            documents.pop_back();
            continue;
        }
        // Route only after checking the source MIME and any grep snapshot.
        if (options.reveal_positions()) doc.reveal();
    }

    if (options.grep && !options.folder && !options.review && !options.filtering()) {
        if (int error = resolve_encodings(documents, handlers, options, review)) return error;
        if (!report.name && review.failure) return review.failure;
    }
    for (const auto &doc : documents)
        if (!handlers[doc.mime].count++) types.push_back(doc.mime);

    // Re-read each selected source after the prompts. Subsequent matches
    // share the result only while the exact file version remains current.
    if (options.grep) for (auto &[key, source] : options.grep->sources) source.checked = false;

    // Export never consults or updates application associations.
    if (mode == Mode::Print0) {
        if (reviewed_export && dprintf(review.tty, "Save %s to %s%s%s\n",
                options.positioned_list ? "positions0" : "files0", printable(options.export_selected).c_str(),
                options.export_base ? " relative to " : " (absolute paths)",
                options.export_base ? printable(options.export_root.path()).c_str() : "") < 0) return AssociationError;
        int error = review.confirm(types, handlers, documents, true);
        if (error == Cancelled) dprintf(review.tty, "xdg-open: cancelled\n");
        if (error) return error;
        if (!options.project_current()) return Conflict;
        close(review.tty);
        review.tty = -1;
        if (reviewed_export) {
            if (int result = reviewed_export->from_review(documents, handlers)) return result;
            return review.failure;
        }
        if (options.clipboard && !options.clipboard->confirm()) return Conflict;
        if (int result = emit_paths(options, documents, handlers, {})) return result;
        return review.failure;
    }

    XdgRegistry::Versions versions;
    XdgRegistry::Choices choices;
    // Snapshot all types before the first prompt, including later groups.
    for (const auto &mime : types) {
        auto &handler = handlers.at(mime);
        if (options.filtering()) {
            // No default is a legitimate non-match for --filter-app. It does
            // not prevent selecting a recognized type with --filter-mime.
            int error;
            auto &version = versions[mime];
            handler.app = XdgRegistry::read_only_default(mime, version, error);
            if (error) return registry_error("xdg-open", mime, error);
            if (!version.require_profile(versions.at(types.front()))) return registry_error("xdg-open", mime, EAGAIN);
            continue;
        }
        auto &apps = handler.candidates;
        const auto &supported = XdgRegistry::document_types();
        if (persist && std::find(supported.begin(), supported.end(), mime) == supported.end()) {
            fprintf(stderr, "xdg-open: account overrides unsupported for %s\n", mime.c_str());
            return AssociationError;
        }
        if (mode == Mode::Reset) {
            if (int error = XdgRegistry::read_version(mime, versions[mime])) return registry_error("xdg-open", mime, error);
            choices[mime] = {};
            continue;
        }
        bool only_default = (mode == Mode::Open && !options.szponter_selection()) || mode == Mode::Query;
        int error = resolve("xdg-open", mime, apps, only_default, versions[mime]);
        if (!error && options.szponter_selection()) {
            auto receiver = std::find_if(apps.begin(), apps.end(), Handler::reveals);
            if (receiver == apps.end()) {
                fputs("xdg-open: Szponter selection handler unavailable\n", stderr);
                error = AssociationError;
            } else std::iter_swap(apps.begin(), receiver);
        } else if (!error && (options.review || report.versioned) && options.positioned_list) {
            apps.erase(std::remove_if(apps.begin(), apps.end(), [&](const XdgApp &app) {
                return report.versioned ? app.position_format() != XdgApp::PositionFormat::SzpontEdit :
                                          app.position_format() == XdgApp::PositionFormat::Unsupported;
            }), apps.end());
            if (apps.empty()) {
                fprintf(stderr, "xdg-open: no position-aware editor for %s; try --choose or --app szpontedit\n", mime.c_str());
                error = AssociationError;
            }
        }
        if (!error && mode == Mode::App) {
            auto found = select_app("xdg-open", mime, apps, options.id);
            if (found) handler.app = *found;
            else error = AssociationError;
        } else if (!error) handler.app = apps.front();
        if (error) {
            if (!options.review && !report.name) return error;
            if (report.name) for (const auto &doc : documents)
                if (doc.mime == mime) report.mark(doc.input_index, report.NoApp);
            if (options.review && dprintf(review.tty, "No usable association: %s (%zu documents)\n", mime.c_str(), handler.count) < 0)
                return prompt_error();
            review.missing += handler.count;
            review.failure = error;
            handler.count = 0;
        }
        if (options.review && mode != Mode::Choose) apps.clear();
    }
    if (options.filtering()) {
        if (int error = emit_paths(options, documents, handlers, versions)) return error;
        return review.failure;
    }
    if (mode == Mode::List || mode == Mode::Query || (mode == Mode::Choose && !options.review && !report.name))
        for (const auto &doc : documents) if (!doc.current()) return doc.invalid();
    if (mode == Mode::List || mode == Mode::Query) {
        for (const auto &mime : types) {
            const auto &handler = handlers.at(mime);
            if (mode == Mode::Query) printf("%s\t%s\n", mime.c_str(), printable(handler.app.id).c_str());
            else for (const auto &app : handler.candidates)
                printf("%s\t%c\t%s\t%s%s\n", mime.c_str(), app.id == handler.app.id ? '*' : '-',
                       printable(app.id).c_str(), printable(app.name).c_str(), app.terminal ? " (terminal)" : "");
        }
        return 0;
    }
    if (mode == Mode::Choose || options.review) {
        const int tty = options.review ? review.tty : open("/dev/tty", O_RDWR | O_CLOEXEC);
        if (tty < 0) { perror("xdg-open: /dev/tty"); return prompt_error(); }
        int error = 0;
        if (mode == Mode::Choose) {
            for (const auto &mime : types) {
                auto &handler = handlers.at(mime);
                if (handler.count && (error = choose(tty, mime, handler))) break;
            }
        }
        if (!error && options.review) error = review.confirm(types, handlers, documents, false);
        if (!error && options.review && options.grep && !options.folder) error = resolve_encodings(documents, handlers, options, review);
        close(tty);
        review.tty = -1;
        if (!error && options.clipboard && !options.clipboard->confirm()) error = Conflict;
        if (!error && !options.project_current()) error = Conflict;
        if (error == Cancelled) fputs("xdg-open: cancelled\n", stderr);
        if (error) {
            if (!report.name || report.retry) return error;
            for (const auto &doc : documents)
                if (handlers.at(doc.mime).count) report.mark(doc.input_index, report.Cancel);
            return finish(options, {}, 0, error);
        }
    }

    // Preserve operand order when different MIME types share one %F/%U.
    FolderGroups folders;
    OpenPositionBatch positions;
    PositionInterpretations interpretations;
    if (report.versioned) for (const auto &doc : documents) {
        const auto &handler = handlers.at(doc.mime);
        if (!handler.count || (options.review && !handler.selected && !doc.selected)) continue;
        if (options.remaining0) options.pending_positions.insert(doc.input_index);
        if (!options.folder) interpretations.add(doc);
    }
    for (auto &doc : documents) {
        auto &handler = handlers.at(doc.mime);
        if (!handler.count) continue;
        if (options.review && !handler.selected && !doc.selected) {
            // Narrowing a retry must not permanently discard other hits.
            if (!report.retry || (!options.reveal_positions() && !report.versioned)) report.mark(doc.input_index, report.Skipped);
            continue;
        }
        if (interpretations.conflicting(doc)) {
            fprintf(stderr, "xdg-open: conflicting encodings for %s; review and select one interpretation\n",
                    printable(doc.path).c_str());
            if (!report.name && !options.review) return finish(options, {}, 0, Conflict);
            report.mark(doc.input_index, report.EncodingConflict);
            review.failure = Conflict;
            continue;
        }
        if (doc.folder || doc.workspace()) {
            folders.add(batches, &handler, std::move(doc));
            continue;
        }
        if (options.remember) choices[doc.mime] = handler.app.id;
        if (doc.position.line) {
            if (doc.grep && !doc.grep->verify(doc.grep_index, doc)) {
                report.mark(doc.input_index, report.Changed);
                fprintf(stderr, "xdg-open: skipping stale grep match #%zu: %s\n", doc.input_index + 1,
                        printable(doc.path).c_str());
                review.failure = DocumentError;
                continue;
            }
            if (!doc.current()) {
                if (doc.grep) { report.mark(doc.input_index, report.Changed); review.failure = doc.invalid(); continue; }
                if (!report.name) return report.versioned ? finish(options, {}, 0, doc.invalid()) : doc.invalid();
                report.mark(doc.input_index, report.Changed);
                review.failure = DocumentError;
                continue;
            }
            const auto format = handler.app.position_format();
            if (format == XdgApp::PositionFormat::Unsupported) {
                fprintf(stderr, "xdg-open: %s cannot open a text position; use --app szpontedit or the system nano.desktop\n",
                        printable(handler.app.id).c_str());
                if (!report.name) return AssociationError;
                report.mark(doc.input_index, report.NoApp);
                review.failure = AssociationError;
                continue;
            }
            // Only extend the last compatible run: never move a match ahead
            // of an intervening launch or collapse repeated locations.
            bool split = format != XdgApp::PositionFormat::SzpontEdit || batches.empty() ||
                         Handler::key(batches.back().handler->app) != Handler::key(handler.app);
            if (format == XdgApp::PositionFormat::SzpontEdit && !fit_position(positions, doc, split)) return DocumentError;
            if (split) batches.push_back({&handler, {}});
            batches.back().documents.push_back(std::move(doc));
            continue;
        }
        const auto limit = mode == Mode::Reset ? documents.size() : handler.app.document_batch_size();
        auto batch = std::find_if(batches.begin(), batches.end(), [&](const Batch &candidate) {
            return candidate.documents.size() < limit && Handler::key(candidate.handler->app) == Handler::key(handler.app);
        });
        if (batch == batches.end()) batch = batches.insert(batch, Batch{&handler, {}});
        batch->documents.push_back(std::move(doc));
    }
    if (mode == Mode::Reset) return publish(batches, mode, choices, versions);
    if (options.preview) {
        if (int error = validate_selection(batches, mode)) return error;
        for (const auto &batch : batches) {
            if (printf("folder\t%s\n", printable(batch.documents.front().parent).c_str()) < 0) return DocumentError;
            for (const auto &file : batch.selection(0, batch.documents.size()))
                if (printf("select\t%s\n", printable(file.path).c_str()) < 0) return DocumentError;
        }
        return fflush(stdout) ? int(DocumentError) : review.failure;
    }
    const auto terminal = DesktopConfig::load().terminal;
    if (options.expansion) {
        if (int error = validate_selection(batches, mode)) return finish(options, batches, 0, error);
        if (!options.project_current()) return finish(options, batches, 0, Conflict);
    }
    if (options.state && options.review && options.grep && !options.folder) {
        // Compact only after review, so skipped records cannot be resumed.
        std::vector<std::string> selected;
        for (auto &batch : batches) for (auto &doc : batch.documents) {
            selected.push_back(std::move(options.operands[doc.input_index]));
            doc.input_index = selected.size() - 1;
        }
        options.operands = std::move(selected);
    }
    if (options.state && !dispatch.create(options, batches, terminal)) {
        fputs("xdg-open: cannot pin selection or create a new journal; no groups launched\n", stderr);
        return DocumentError;
    }
    return launch(options, batches, review, dispatch, terminal, choices, versions);
}

namespace SzpontDesktop::Collection {
int launch(Options &options, std::vector<Batch> &batches, Review &review, Dispatch &dispatch,
           const std::string &terminal, const XdgRegistry::Choices &choices, const XdgRegistry::Versions &versions) {
    const auto mode = options.mode;
    auto &report = options.failures;
    if (batches.empty()) return finish(options, batches, 0, review.failure);
    if (!options.manifest_current()) return finish(options, batches, 0, Conflict);
    if (!report.checkpoint(options.operands)) return DocumentError;
    // Check every selected nano operand before publishing any defaults or
    // starting the first group. Keep rejected groups pending for --remaining0.
    int rejection = 0;
    for (auto &batch : batches) {
        if (batch.handler->app.document_receiver() != XdgApp::Receiver::Nano) continue;
        const auto &doc = batch.documents.front(); // nano.desktop takes one %f
        if (!doc.base_current()) return finish(options, batches, 0, doc.invalid());
        if (doc.require_utf8()) continue;
        batch.rejected = true;
        report.mark(doc.input_index, report.issue(errno, errno == ECANCELED ? report.Changed : report.Encoding));
        rejection = errno == ECANCELED ? doc.invalid() : DocumentError;
    }
    if (rejection) {
        if ((!options.review && !report.name) || std::all_of(batches.begin(), batches.end(), [](const Batch &b) { return b.rejected; }))
            return finish(options, batches, 0, rejection);
        review.failure = rejection;
    }
    // Check the same DISPLAY and XAUTHORITY that execvp will inherit. A stale
    // DISPLAY would otherwise only fail after the exec status pipe closed.
    const char *display = getenv("DISPLAY");
    auto display_error = [&] {
        if (report.name) for (const auto &batch : batches) if (!batch.rejected)
            for (const auto &doc : batch.documents) report.mark(doc.input_index, report.DisplayError);
        return options.base_directory || options.positioned_list || report.name ? finish(options, batches, 0, LaunchError) : int(LaunchError);
    };
    if (!display || !*display) {
        fputs("xdg-open: no graphical session (DISPLAY is not set)\n", stderr);
        return display_error();
    }
    Display *connection = XOpenDisplay(display);
    if (!connection) {
        fprintf(stderr, "xdg-open: cannot open X display %s\n", display);
        return display_error();
    }
    XCloseDisplay(connection);
    if (options.remember) {
        if (int error = publish(batches, mode, choices, versions)) return finish(options, batches, 0, error);
    } else if (batches.size() > 1 && !options.folder && !options.review && !report.name) {
        // Reject a stale selection before launching the first group.
        if (int error = validate_selection(batches, mode)) return finish(options, batches, 0, error);
    }
    size_t launched = 0;
    for (auto &batch : batches) {
        if (batch.rejected) continue;
        const auto &app = batch.handler->app;
        size_t limit = batch.documents.size();
        while (batch.handed_off < batch.documents.size()) {
            const size_t start = batch.handed_off;
            size_t count = std::min(limit, batch.documents.size() - start);
            auto mark = [&](OpenCollectionReport::Reason reason) {
                if (report.name) for (size_t i = start; i < start + count; ++i)
                    report.mark(batch.documents[i].input_index, reason);
            };
            std::vector<DocumentLaunch::File> files;
            size_t rejected = batch.documents.size();
            int error = batch.validate(start, count, mode, &files, &rejected);
            int validation_issue = errno;
            auto skip_invalid = [&] {
                // Rebuild the envelope from surviving snapshots, including after
                // an E2BIG split or a blocking intent checkpoint.
                const auto &doc = batch.documents[rejected];
                fprintf(stderr, "xdg-open: skipping stale document: %s\n", printable(doc.path).c_str());
                review.failure = error;
                report.mark(doc.input_index, report.issue(validation_issue, report.Changed));
                batch.documents.erase(batch.documents.begin() + rejected);
            };
            // A replaced base invalidates the whole collection, not just one
            // review item. Check again after handler resolution and probing.
            if (!batch.documents[start].base_current()) error = DocumentError;
            else if (!options.expansion && !options.folder_project && (options.review || report.name) && rejected < batch.documents.size()) {
                skip_invalid();
                continue;
            }
            // The first group's re-probe and any E2BIG retries may take time.
            // Recheck the whole approval before committing to the first exec.
            if (!error && !launched && !options.review && !report.name && (options.folder || options.files0_from || !options.approved.empty()))
                error = current_selection(batches);
            if (!error && options.expansion && !launched) {
                error = current_selection(batches);
                if (!error && !options.manifest_current()) error = Conflict;
            }
            if (!error && !dispatch.matches(batch, terminal)) {
                fprintf(stderr, "xdg-open: application changed: %s\n", app.id.c_str());
                error = Conflict;
            }
            if (options.manifest_version && !options.manifest_current())
                return finish(options, batches, launched, launched ? PartialLaunch : Conflict);
            if (!error && !dispatch.record(batch, start, count, Dispatch::Unknown))
                return launched ? PartialLaunch : DocumentError;
            if (!error && report.name) {
                mark(report.Unknown);
                if (!report.checkpoint(options.operands)) return launched ? PartialLaunch : DocumentError;
            }
            if (!error && (options.state || options.resume || report.name)) {
                // fsync may block. Recheck the exact selection after the durable
                // intent, immediately before handing off the original envelope.
                error = batch.validate(start, count, mode, nullptr, &rejected);
                validation_issue = errno;
                if (!options.folder_project && (report.name || options.grep || options.resume) && rejected < batch.documents.size() &&
                    batch.documents[start].base_current()) {
                    if (!dispatch.record(batch, start, count, Dispatch::Failed, ECANCELED))
                        return launched ? PartialLaunch : DocumentError;
                    mark(report.Unsent);
                    skip_invalid();
                    continue;
                }
                if (!error && !dispatch.matches(batch, terminal)) error = Conflict;
                if (!error && (options.state || options.resume) && !dispatch.journal.current()) {
                    fputs("xdg-open: dispatch journal changed; dispatch stopped\n", stderr);
                    return launched ? PartialLaunch : Conflict;
                }
                if (!error && report.name && !report.attached()) {
                    fputs("xdg-open: collection report changed; dispatch stopped\n", stderr);
                    return launched ? PartialLaunch : Conflict;
                }
                if (!error && !options.manifest_current()) error = Conflict;
                if (error && !dispatch.record(batch, start, count, Dispatch::Failed, ECANCELED))
                    return launched ? PartialLaunch : DocumentError;
            }
            if (error && report.name) {
                mark(error == DocumentError ? report.Changed : report.NoApp);
                review.failure = error;
                break;
            }
            if (!error) {
                if (batch.hand_off(start, count, files, terminal, options.nano_completion) >= 0) {
                    mark(report.Delivered);
                    if (!options.pending_positions.empty())
                        for (size_t i = start; i < start + count; ++i)
                            options.pending_positions.erase(batch.documents[i].input_index);
                    batch.handed_off += count;
                    ++launched;
                    if (!report.checkpoint(options.operands)) return PartialLaunch;
                    if (!dispatch.record(batch, start, count, Dispatch::Confirmed)) return PartialLaunch;
                    continue;
                }
                const int issue = errno;
                // A broken exec status pipe cannot establish non-delivery.
                if (issue != EIO && !dispatch.record(batch, start, count, Dispatch::Failed, issue))
                    return launched ? PartialLaunch : DocumentError;
                if (issue == E2BIG && files.size() > 1) { mark(report.Unsent); limit = count / 2; continue; }
                if (issue == ECANCELED && files.front().needs_position_metadata() &&
                    app.document_receiver() == XdgApp::Receiver::Editor) {
                    // The child rejected the entire exec. Drop only stale
                    // snapshots and stage a fresh sealed stream for survivors.
                    for (size_t i = start; i < start + count; ++i) {
                        if (batch.documents[i].current()) continue;
                        rejected = i;
                        error = DocumentError;
                        skip_invalid();
                        break;
                    }
                    if (error) continue;
                }
                if (report.name) {
                    mark(issue == EIO ? report.Unknown : issue == ECANCELED ? report.Changed :
                         issue == EILSEQ ? report.Encoding : issue == EACCES || issue == EPERM ? report.Denied :
                         issue == ENOENT ? report.NoApp : report.LaunchFailed);
                    if (issue == EIO) for (size_t i = start; i < start + count; ++i)
                        report.items[batch.documents[i].input_index].uncertain = true;
                }
                if ((issue == ECANCELED || issue == EILSEQ) && app.document_receiver() == XdgApp::Receiver::Nano) {
                    // XdgApp already reported the path and the specific reason.
                    error = issue == ECANCELED ? batch.documents[start].invalid() : DocumentError;
                    if (options.review) { review.failure = error; break; }
                } else {
                    fprintf(stderr, "xdg-open: cannot launch %s for %s: %s\n",
                            app.id.c_str(), files.front().path.c_str(), strerror(issue));
                    error = LaunchError;
                }
            }
            // Never shrink an approved window to the surviving files: a later
            // retry of the stale subset would open the same directory twice.
            if (report.name || options.folder_project) { review.failure = error; break; }
            if (options.remember) fputs("xdg-open: account defaults already saved\n", stderr);
            if (!launched) return finish(options, batches, launched, error);
            if (options.folder)
                fprintf(stderr, "xdg-open: opened %zu of %zu folders; remaining folders not opened\n", launched, batches.size());
            else fprintf(stderr, "xdg-open: already launched %zu groups; remaining documents not opened\n", launched);
            return finish(options, batches, launched,
                          error == DocumentLaunch::stale_result ? DocumentLaunch::partial_stale_result : PartialLaunch);
        }
    }
    return finish(options, batches, launched, launched && review.failure ? PartialLaunch : review.failure);
}
} // namespace
