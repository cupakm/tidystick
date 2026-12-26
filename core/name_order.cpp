// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "name_order.h"

#include "locale_setting.h"

#include <QByteArray>
#include <QLocale>

#include <algorithm>
#include <iterator>

namespace tidystick {

QLocale collation_locale(const QByteArray& lc_all, const QByteArray& lc_collate, const QByteArray& lang) {
    const QByteArray setting = locale_setting(lc_all, lc_collate, lang);
    // The codeset and the modifier ("sk_SK.UTF-8@euro") do not tell the language.
    const QLocale locale(QString::fromLatin1(setting).section(u'.', 0, 0).section(u'@', 0, 0));
    // The C locale compares bytes, without numbers.
    return is_c_locale(setting) || locale.language() == QLocale::C ? QLocale(QLocale::English) : locale;
}

QLocale collation_locale_from_environment() {
    return collation_locale(qgetenv("LC_ALL"), qgetenv("LC_COLLATE"), qgetenv("LANG"));
}

NameOrder::NameOrder() : NameOrder(collation_locale_from_environment()) {}

NameOrder::NameOrder(const QLocale& locale) : m_collator(locale) {
    m_collator.setNumericMode(true);
    m_collator.setCaseSensitivity(Qt::CaseInsensitive);
}

bool NameOrder::operator()(const QString& left, const QString& right) const {
    const int order = m_collator.compare(left, right);
    return order != 0 ? order < 0 : left < right;
}

std::vector<bool> longest_growing(const std::vector<int>& values) {
    std::vector<std::size_t> ends;    // of the best run of each length, the place of its last value
    std::vector<std::size_t> before(values.size());
    for (std::size_t place = 0; place < values.size(); ++place) {
        if (values[place] < 0) {
            continue;
        }
        const auto found = std::ranges::lower_bound(ends, values[place], {},
                                                    [&values](std::size_t end) { return values[end]; });
        before[place] = found == ends.begin() ? place : *std::prev(found);
        if (found == ends.end()) {
            ends.push_back(place);
        } else {
            *found = place;
        }
    }
    std::vector<bool> member(values.size());
    if (!ends.empty()) {
        std::size_t place = ends.back();
        member[place] = true;
        while (before[place] != place) {
            place = before[place];
            member[place] = true;
        }
    }
    return member;
}

} // namespace tidystick
