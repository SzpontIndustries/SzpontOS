#include <SzpontUI/SzpontUI.hpp>
#include "ImageViewerWindow.hpp"

using namespace SzpontUI;
using namespace SzpontView;

int main(int argc, char *argv[]) {
    Application app(argc, argv);

    auto window = std::make_shared<ImageViewerWindow>();
    window->show();
    std::vector<std::string> documents;
    for (int i = 1; i < argc; ++i)
        if (argv[i] && *argv[i]) documents.emplace_back(argv[i]);
    if (!documents.empty()) window->open_files(documents);

    return app.exec();
}
