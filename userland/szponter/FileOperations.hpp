#pragma once

#include <string>
#include <stdio.h>

namespace Szponter::FileOperations {

struct Result {
    bool ok{false};
    int error{0};
    std::string detail;
    bool conflict{false};
    bool published{false};
};

struct Transfer {
    file_version_t source, directory;
    bool moving;
};
Result transfer(const std::string &source, const std::string &destination, const Transfer &expected);
Result remove(const std::string &path);

} // namespace Szponter::FileOperations
