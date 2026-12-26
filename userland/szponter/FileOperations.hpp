#pragma once

#include <string>
#include <stdio.h>
#include <memory>

namespace Szponter::FileOperations {

struct Result {
    bool ok{false};
    int error{0};
    std::string detail;
    bool conflict{false};
    bool published{false};
    bool partial{false};
};

struct Transfer {
    file_version_t source, directory;
    bool moving;
};
Result transfer(const std::string &source, const std::string &destination, const Transfer &expected);

struct Removal;
using RemovePlan = std::shared_ptr<Removal>;
Result prepare_remove(const std::string &path, const file_version_t &source,
                      const file_version_t &directory, RemovePlan &plan);
Result commit_remove(RemovePlan plan);

} // namespace Szponter::FileOperations
