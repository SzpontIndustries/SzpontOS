#include <SzpontUI/SzpontUI.hpp>
#include "ImageViewerWindow.hpp"
#include "CollectionInput.hpp"
#include <fcntl.h>
#include <sys/stat.h>
#include "../szpontdesktop/include/DocumentLaunch.hpp"

using namespace SzpontUI;
using namespace SzpontView;

int main(int argc, char *argv[]) {
    namespace Launch = SzpontDesktop::DocumentLaunch;
    ImageViewerWindow::Collection selection;
    const bool guarded = Launch::present(argc, argv);
    const bool compare = guarded && argc > 2 && std::string_view(argv[2]) == "--compare";
    if (guarded && ((compare && (argc != 6 || std::string_view(argv[3]) != "--")) ||
                    !Launch::decode(argc, argv, compare ? 4 : 2, "/usr/bin/szpontview", selection))) {
        std::fprintf(stderr, tr("SzpontView: invalid document launch metadata\n").render().c_str());
        return 2;
    }
    std::optional<CollectionInput> input;
    std::vector<std::string> documents;
    const bool direct_compare = !guarded && argc > 1 && std::string_view(argv[1]) == "--compare";
    const bool import = !guarded && argc > 1 && std::string_view(argv[1]) == "--import-project";
    const bool recover = !guarded && argc > 1 && std::string_view(argv[1]) == "--recover-project";
    const bool project = recover || import || (!guarded && argc > 1 && std::string_view(argv[1]) == "--open-project");
    if (project) {
        if (argc != 3 || !*argv[2]) {
            std::fprintf(stderr, tr("Usage: szpontview (--open-project | --import-project | --recover-project) DIRECTORY\n").render().c_str());
            return 2;
        }
    } else if (direct_compare) {
        int first = argc > 2 && std::string_view(argv[2]) == "--" ? 3 : 2;
        if (argc != first + 2 || !*argv[first] || !*argv[first + 1]) {
            std::fprintf(stderr, tr("Usage: szpontview --compare [--] IMAGE_A IMAGE_B\n").render().c_str());
            return 2;
        }
        for (int i = first; i < argc; ++i) selection.push_back({argv[i], {}, {}});
    } else if (selection.empty()) {
        constexpr std::string_view prefix = "--files0-from=";
        constexpr std::string_view base_prefix = "--base-directory=";
        const char *source = nullptr, *base = nullptr;
        auto usage = [] {
            std::fprintf(stderr, tr("Usage: szpontview [--base-directory=DIR] --files0-from=FILE (use - for stdin)\n").render().c_str());
            return 2;
        };
        bool literal = false;
        for (int i = 1; i < argc; ++i) {
            std::string_view arg(argv[i]);
            if (!literal && arg == "--") { literal = true; continue; }
            if (!literal && (arg == "--files0-from" || arg.substr(0, prefix.size()) == prefix)) {
                if (source || arg.size() <= prefix.size()) return usage();
                source = argv[i] + prefix.size();
            } else if (!literal && (arg == "--base-directory" || arg.substr(0, base_prefix.size()) == base_prefix)) {
                if (base || arg.size() <= base_prefix.size()) return usage();
                base = argv[i] + base_prefix.size();
            } else if (!arg.empty()) documents.emplace_back(arg);
        }
        if (source || base) {
            if (!source || argc != (base ? 3 : 2)) return usage();
            input.emplace();
            if (base) {
                input->base = std::make_shared<PortableCollection>();
                if (!input->base->pin(base)) {
                    std::fprintf(stderr, tr("SzpontView: cannot verify base directory: %s\n").render().c_str(), base);
                    return 2;
                }
            }
            int fd = STDIN_FILENO;
            if (strcmp(source, "-")) {
                do { fd = open(source, O_RDONLY | O_CLOEXEC | O_NONBLOCK); } while (fd < 0 && errno == EINTR);
                struct stat st{};
                if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) {
                    std::fprintf(stderr, tr("SzpontView: cannot open regular list file: %s\n").render().c_str(), source);
                    if (fd >= 0) close(fd);
                    return 2;
                }
            }
            // Pin before potentially blocking on stdin, and release the pipe before starting X11.
            input->read_from(fd);
            close(fd);
            if (input->base && !input->base->current()) {
                std::fprintf(stderr, "SzpontView: %s\n", tr(PortableCollection::changed).render().c_str());
                return 2;
            }
        }
    }
    Application app(argc, argv);
    // Seed from the account profile after Application enables monitoring,
    // before either viewer starts its decoder and journal workers.
    ViewerLocale::instance().follow_profile();

    auto window = std::make_shared<ImageViewerWindow>();
    window->show();
    // Explicit launches keep their verified selection even if the user
    // decides to recover a different document in the first window.
    std::shared_ptr<ImageViewerWindow> recovery;
    using Mode = ImageViewerWindow::ProjectMode;
    if (project) window->open_project(argv[2], recover ? Mode::Recover : import ? Mode::Import : Mode::Open);
    else if (input || !selection.empty() || !documents.empty()) {
        if (compare || direct_compare) window->open_comparison(selection);
        else if (input) window->open_files0(std::move(*input));
        else if (!selection.empty()) {
            CollectionInput batch;
            bool review = false;
            for (const auto &file : selection) {
                bool manifest = Launch::manifest(file.path) == Launch::Manifest::Files;
                review |= manifest;
                batch.sources.push_back({file, manifest});
            }
            if (review) window->open_files0(std::move(batch));
            else window->open_approved(selection);
        }
        else window->open_files(documents);
        window->start_session([&recovery] {
            recovery = std::make_shared<ImageViewerWindow>();
            recovery->show();
            return recovery.get();
        });
    } else window->start_session();

    return app.exec();
}
