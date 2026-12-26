// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Holds what the audio preview reads of its file (app/preview_file.cpp), linked over pread with --wrap
// (CMakeLists.txt). For one source file of a program.
#pragma once

#include "reading_gate.h"

#include <cstddef>

#include <sys/types.h>

using PreviewReadGate = ReadingGate<struct ReadingOfThePreview>;

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" ssize_t __real_pread(int file, void* bytes, std::size_t count, off_t offset);

// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-definitions-in-headers): the name --wrap links over, one file includes it
extern "C" ssize_t __wrap_pread(int file, void* bytes, std::size_t count, off_t offset) {
    PreviewReadGate::pass();
    return __real_pread(file, bytes, count, offset);
}
