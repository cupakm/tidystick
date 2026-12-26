// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QIcon>

namespace tidystick {

// The program's icon: the desktop theme's, else the bundled one.
QIcon app_icon();

// The bundled one, every size of its own drawing.
QIcon bundled_app_icon();

} // namespace tidystick
