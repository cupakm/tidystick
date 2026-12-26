// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "error.h"
#include "sort_folder.h"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <print>
#include <span>

namespace {

// The program and the folder.
constexpr std::size_t argument_count = 2;

int run(std::span<char*> arguments) {
    if (arguments.size() != argument_count) {
        std::println(stderr, "Usage: tidystick-sort FOLDER");
        return EXIT_FAILURE;
    }
    const auto result = tidystick::sort_folder(arguments[1]);
    if (!result) {
        std::println(stderr, "{}", tidystick::message(result.error()).toStdString());
        return EXIT_FAILURE;
    }
    std::println("In order. Folders changed: {} of {}.", result->folders_reordered, result->folders_seen);
    return EXIT_SUCCESS;
}

} // namespace

int main(int argc, char** argv) {
    try {
        return run(std::span(argv, static_cast<std::size_t>(argc)));
    } catch (const std::exception& error) {
        std::fputs(error.what(), stderr);
        std::fputc('\n', stderr);
        return EXIT_FAILURE;
    }
}
