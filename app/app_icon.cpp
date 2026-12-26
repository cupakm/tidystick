// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "app_icon.h"

#include "app_icon_sizes.h"

#include <QSize>

using namespace Qt::StringLiterals;

namespace tidystick {

QIcon app_icon() {
    return QIcon::fromTheme(u"tidystick"_s, bundled_app_icon());
}

QIcon bundled_app_icon() {
    QIcon icon;
    // The sizes CMake bundles (tidystick_icon_sizes in CMakeLists.txt, generated into app_icon_sizes.h).
    for (const int size : bundled_icon_sizes) {
        icon.addFile(u":/tidystick/app/icons/png/tidystick-%1.png"_s.arg(size), QSize(size, size));
    }
    return icon;
}

} // namespace tidystick
