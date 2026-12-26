// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QApplication>
#include <QIcon>
#include <QString>
#include <QStyle>

namespace tidystick {

// The theme's icon of the name, or the style's standard one where the theme lacks it: a picture is always there.
// Debian's Adwaita has only the symbolic variant of names such as "dialog-warning", which the name alone does not
// find.
[[nodiscard]] inline QIcon themed_icon(const QString& name, QStyle::StandardPixmap fallback) {
    const QIcon icon = QIcon::fromTheme(name);
    return icon.isNull() ? QApplication::style()->standardIcon(fallback) : icon;
}

} // namespace tidystick
