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
    if (!selection.empty()) window->open_approved(selection);
    else {
        std::vector<std::string> documents;
        for (int i = 1; i < argc; ++i)
            if (argv[i] && *argv[i]) documents.emplace_back(argv[i]);
        if (!documents.empty()) window->open_files(documents);
        else window->resume_collection(true);
    }

    return app.exec();
}
