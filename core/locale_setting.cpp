// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "locale_setting.h"

namespace tidystick {

QByteArray locale_setting(const QByteArray& lc_all, const QByteArray& category, const QByteArray& lang) {
    for (const QByteArray& setting : {lc_all, category, lang}) {
        if (!setting.isEmpty()) {
            return setting;
        }
    }
    return {};
}

bool is_c_locale(const QByteArray& setting) {
    // C.UTF-8 is the C locale with a codeset: glibc's gettext ignores LANGUAGE there too.
    const QByteArray name = setting.left(setting.indexOf('.') >= 0 ? setting.indexOf('.') : setting.size());
    return name.isEmpty() || name == "C" || name == "POSIX";
}

} // namespace tidystick
