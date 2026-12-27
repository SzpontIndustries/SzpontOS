#include <SzpontUI/SzpontUI.hpp>
#include "ImageViewerWindow.hpp"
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
    Application app(argc, argv);

    auto window = std::make_shared<ImageViewerWindow>();
    window->show();
    std::vector<std::string> documents;
    if (selection.empty()) {
        for (int i = 1; i < argc; ++i)
            if (argv[i] && *argv[i]) documents.emplace_back(argv[i]);
    }
    // Explicit launches keep their verified selection even if the user
    // decides to recover a different document in the first window.
    std::shared_ptr<ImageViewerWindow> requested;
    if (!selection.empty() || !documents.empty()) {
        auto viewer = window.get();
        if (window->review_recovery([viewer] { viewer->close(); })) {
            requested = std::make_shared<ImageViewerWindow>();
            requested->show();
            viewer = requested.get();
        }
        if (!selection.empty()) viewer->open_approved(selection);
        else viewer->open_files(documents);
    } else if (!window->review_recovery([viewer = window.get()] { viewer->resume_collection(true); }))
        window->resume_collection(true);

    return app.exec();
}
