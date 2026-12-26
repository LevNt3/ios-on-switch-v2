// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_KERNEL_TESTS_TEST_TEXT_H
#define SWITCH_KERNEL_TESTS_TEST_TEXT_H

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "bazel/testing/source_text.h"

namespace switch_ios::test {

inline std::string ReadRunfile(const char *path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        ADD_FAILURE() << "cannot read " << path;
        return {};
    }
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

inline std::string ReadFile(const std::filesystem::path &path)
{
    return ReadRunfile(path.c_str());
}

}  // namespace switch_ios::test

#endif  // SWITCH_KERNEL_TESTS_TEST_TEXT_H
