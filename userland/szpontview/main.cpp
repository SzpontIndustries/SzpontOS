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
    if (Launch::present(argc, argv) && !Launch::decode(argc, argv, 2, "/usr/bin/szpontview", selection)) {
        std::fprintf(stderr, "SzpontView: invalid document launch metadata\n");
        return 2;
    }
    std::optional<CollectionInput> input;
    std::vector<std::string> documents;
    if (selection.empty()) {
        constexpr std::string_view prefix = "--files0-from=";
        bool literal = false;
        for (int i = 1; i < argc; ++i) {
            std::string_view arg(argv[i]);
            if (!literal && arg == "--") { literal = true; continue; }
            if (!literal && (arg == "--files0-from" || arg.substr(0, prefix.size()) == prefix)) {
                if (argc != 2 || arg.size() <= prefix.size()) {
                    std::fprintf(stderr, "Usage: szpontview --files0-from=FILE (use - for stdin)\n");
                    return 2;
                }
                const char *source = argv[i] + prefix.size();
                int fd = STDIN_FILENO;
                if (strcmp(source, "-")) {
                    do { fd = open(source, O_RDONLY | O_CLOEXEC | O_NONBLOCK); } while (fd < 0 && errno == EINTR);
                    struct stat st{};
                    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) {
                        std::fprintf(stderr, "SzpontView: cannot open regular list file: %s\n", source);
                        if (fd >= 0) close(fd);
                        return 2;
                    }
                }
                // Consume the pipeline before starting X11. Close the reader
                // also on early termination so a large producer can exit.
                input.emplace();
                input->read_from(fd);
                close(fd);
            } else if (!arg.empty()) documents.emplace_back(arg);
        }
    }
    Application app(argc, argv);

    auto window = std::make_shared<ImageViewerWindow>();
    window->show();
    // Explicit launches keep their verified selection even if the user
    // decides to recover a different document in the first window.
    std::shared_ptr<ImageViewerWindow> recovery;
    if (input || !selection.empty() || !documents.empty()) {
        if (input) window->open_files0(std::move(*input));
        else if (!selection.empty()) window->open_approved(selection);
        else window->open_files(documents);
        window->start_session([&recovery] {
            recovery = std::make_shared<ImageViewerWindow>();
            recovery->show();
            return recovery.get();
        });
    } else window->start_session();

    return app.exec();
}
