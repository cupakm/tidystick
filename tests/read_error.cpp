// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Loaded into ffmpeg by LD_PRELOAD and built into audio_conversion_test: reads of the file $TIDYSTICK_BAD_FILE from its byte
// $TIDYSTICK_BAD_FROM on fail as from a bad place on a drive, by read (ffmpeg) and by fread (TagLib).
#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace {

constexpr off_t no_bad_place = -1;

// How many bytes of `file` can be read from its place `at` on; `no_bad_place` for a file without one.
off_t bytes_before_the_bad_place(int file, off_t at) {
    const char* const name = std::getenv("TIDYSTICK_BAD_FILE"); // NOLINT(concurrency-mt-unsafe): nothing here sets it
    const char* const from = std::getenv("TIDYSTICK_BAD_FROM"); // NOLINT(concurrency-mt-unsafe): nothing here sets it
    if (name == nullptr || from == nullptr) {
        return no_bad_place;
    }
    std::array<char, PATH_MAX> path{};
    const ssize_t length = readlink(("/proc/self/fd/" + std::to_string(file)).c_str(), path.data(), path.size());
    if (length <= 0 || at < 0 || std::string_view(path.data(), static_cast<std::size_t>(length)) != name) {
        return no_bad_place;
    }
    const off_t bad_from = std::strtoll(from, nullptr, 10); // NOLINT(readability-magic-numbers): decimal
    return std::max(bad_from - at, off_t{0});
}

} // namespace

// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name): the C library's names are reserved ones
extern "C" ssize_t read(int file, void* buffer, std::size_t count) {
    using Read = ssize_t (*)(int, void*, std::size_t);
    static const auto real_read = reinterpret_cast<Read>(dlsym(RTLD_NEXT, "read")); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): dlsym's way
    const off_t readable = bytes_before_the_bad_place(file, lseek(file, 0, SEEK_CUR));
    if (readable == 0 && count > 0) {
        errno = EIO;
        return -1;
    }
    // As a drive does: what lies before the bad place still comes.
    return real_read(file, buffer, readable == no_bad_place ? count : std::min(count, static_cast<std::size_t>(readable)));
}

// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name): the C library's names are reserved ones
extern "C" std::size_t fread(void* buffer, std::size_t size, std::size_t count, FILE* file) {
    using Fread = std::size_t (*)(void*, std::size_t, std::size_t, FILE*);
    static const auto real_fread = reinterpret_cast<Fread>(dlsym(RTLD_NEXT, "fread")); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast): dlsym's way
    const off_t readable = bytes_before_the_bad_place(fileno(file), ftello(file));
    return real_fread(buffer, size, readable == no_bad_place || size == 0 ? count : std::min(count, static_cast<std::size_t>(readable) / size), file);
}
