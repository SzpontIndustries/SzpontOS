#include <SzpontUI/SzpontUI.hpp>
#include "ImageViewerWindow.hpp"

using namespace SzpontUI;
using namespace SzpontView;

int main(int argc, char *argv[]) {
    Application app(argc, argv);

    auto window = std::make_shared<ImageViewerWindow>();
    window->show();
    window->open_image(argc > 1 && argv[1] ? argv[1] : default_wallpaper());

    return app.exec();
}
