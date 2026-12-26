#pragma once

#include <string>

namespace Szponter::FileOperations {

struct Result {
    bool ok{false};
    int error{0};
    std::string detail;
    bool conflict{false};
    bool published{false};
};

Result copy(const std::string &source, const std::string &destination);
Result move(const std::string &source, const std::string &destination);
Result remove(const std::string &path);

} // namespace Szponter::FileOperations
