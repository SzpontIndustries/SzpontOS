#include <SzpontUI/SzpontUI.hpp>
#include "SystemMonitorWindow.hpp"
#include <cstdio>

using namespace SzpontUI;
using namespace SzpontMon;

int main(int argc, char *argv[]) {
    Application app(argc, argv);

    auto window = std::make_shared<SystemMonitorWindow>(860, 580);
    window->show();

    return app.exec();
}
