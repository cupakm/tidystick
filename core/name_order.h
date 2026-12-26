// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QCollator>
#include <QLocale>
#include <QString>

#include <vector>

namespace tidystick {

// The locale whose rules order names, as POSIX picks the one of the collation category: LC_ALL when it is not empty,
// else LC_COLLATE, else LANG. The C and POSIX locales, and an unknown one, give English.
[[nodiscard]] QLocale collation_locale(const QByteArray& lc_all, const QByteArray& lc_collate, const QByteArray& lang);
// The same by the environment variables of this process.
[[nodiscard]] QLocale collation_locale_from_environment();

// Names in the order of the user's language, 2 before 10.
class NameOrder {
public:
    NameOrder();
    explicit NameOrder(const QLocale& locale);
    // Whether the left name comes first; one order for every pair of different names.
    [[nodiscard]] bool operator()(const QString& left, const QString& right) const;

private:
    QCollator m_collator;
};

// Which members of a longest run of growing numbers the values hold; values below zero are in none.
[[nodiscard]] std::vector<bool> longest_growing(const std::vector<int>& values);

} // namespace tidystick
