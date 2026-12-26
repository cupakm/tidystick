// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cerrno>
#include <filesystem>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tidystick {

inline std::system_error last_error(const char* what) {
    return {errno, std::generic_category(), what};
}

// A file or folder of the system's, closed when this goes.
class OpenFile {
public:
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open is one
    OpenFile(const std::filesystem::path& path, int flags) : m_file(open(path.c_str(), flags | O_CLOEXEC, new_file_mode)) {}
    ~OpenFile() {
        if (m_file >= 0) {
            close(m_file);
        }
    }
    OpenFile(OpenFile&& other) noexcept : m_file(std::exchange(other.m_file, -1)) {}
    OpenFile(const OpenFile&) = delete;
    OpenFile& operator=(const OpenFile&) = delete;
    OpenFile& operator=(OpenFile&&) = delete;

    [[nodiscard]] bool is_open() const { return m_file >= 0; }
    [[nodiscard]] int get() const { return m_file; }

    // What close() itself reports counts too.
    void close_checked() {
        if (close(std::exchange(m_file, -1)) != 0) {
            throw last_error("close");
        }
    }

private:
    static constexpr mode_t new_file_mode = 0644;

    int m_file;
};

} // namespace tidystick
