#include <SzpontUI/SzpontUI.hpp>
#include "SzponterWindow.hpp"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace SzpontUI;
using namespace Szponter;

namespace {
class WindowController {
public:
    explicit WindowController(Application &app) : app_(app) {}

    int open(const std::string &path, const file_version_t *expected = nullptr) {
        // Resolve relative arguments against the invoking process's cwd.
        char *resolved = realpath(path.c_str(), nullptr);
        if (!resolved) return errno;
        std::string target(resolved);
        free(resolved);
        struct stat st{};
        if (stat(target.c_str(), &st)) return errno;
        if (!S_ISDIR(st.st_mode)) return ENOTDIR;
        int fd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return errno;
        file_version_t identity{};
        int error = fversion(fd, &identity) ? errno : 0;
        if (error == ENOTSUP || error == ENOSYS) {
            identity = {};
            identity.inode = st.st_ino;
            identity.generation = st.st_dev;
            error = 0;
        }
        if (close(fd) && !error) error = errno;
        if (error) return error;
        // Pin the validated directory through the first asynchronous scan.
        show(target, expected ? expected : &identity);
        return 0;
    }

    void show(const std::string &path = {}, const file_version_t *expected = nullptr) {
        auto window = std::make_shared<SzponterWindow>(880, 560, path, expected);
        auto id = ++next_id_;
        windows_.emplace(id, window);
        window->open_window = [this](const std::string &target, const file_version_t *identity) {
            return open(target, identity);
        };
        window->on_close.connect([this, id] {
            // Window::close still has to save the selection and unregister.
            // For the last window exec() drains X11 before controller teardown.
            app_.set_timeout(0, [this, id] { windows_.erase(id); });
        });
        window->show();
        window->focus_files();
    }

    bool empty() const { return windows_.empty(); }

private:
    Application &app_;
    unsigned long next_id_{};
    std::map<unsigned long, std::shared_ptr<SzponterWindow>> windows_;
};
}

int main(int argc, char *argv[]) {
    Application app(argc, argv);
    WindowController windows(app);
    if (argc < 2) windows.show();
    for (int i = 1; i < argc; ++i) {
        if (int error = windows.open(argv[i]))
            fprintf(stderr, "szponter: cannot open directory '%s': %s\n", argv[i], strerror(error));
    }
    if (windows.empty()) return 1;
    return app.exec();
}
