// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>
#include <QStringList>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>

namespace tidystick {

// What a drive holds, as the user is told before it is erased.
struct HeldFiles {
    int files = 0;
    std::uintmax_t bytes = 0;
    // What the top folder holds.
    QStringList top_names;
    // A file on it tells that it starts a computer.
    bool boot_files = false;

    bool operator==(const HeldFiles&) const = default;
};

// Nothing when it cannot be read whole, or was stopped. Changes nothing.
[[nodiscard]] std::optional<HeldFiles> look_at(const std::filesystem::path& root, const std::stop_token& stop);

} // namespace tidystick
