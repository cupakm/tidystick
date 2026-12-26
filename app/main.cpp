// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "app_icon.h"
#include "audio_conversion.h"
#include "main_window.h"
#include "translations.h"

#include <QApplication>
#include <QLoggingCategory>

#include <string_view>

int main(int argc, char** argv) {
    tidystick::survive_a_file_size_limit();
    // No informational logging on the console: debug and info never print, warnings and errors stay on stderr.
    QLoggingCategory::setFilterRules(QStringLiteral("*.debug=false\n*.info=false\nqt.core.qfuture.continuations.warning=false"));
    // No Vulkan driver probe: the app draws no Vulkan itself, and the probe prints Mesa's conformance warning.
    constexpr std::string_view all_drivers = "*";
    qputenv("VK_LOADER_DRIVERS_DISABLE", QByteArray(all_drivers.data(), static_cast<qsizetype>(all_drivers.size())));
    const QApplication application(argc, argv);
    // The probe is over with the application's construction; a program started later (the browser of Help > Manual
    // or Website) does not get the variable.
    qunsetenv("VK_LOADER_DRIVERS_DISABLE");
    QCoreApplication::setOrganizationName(QStringLiteral("tidystick"));
    QCoreApplication::setApplicationName(QStringLiteral("tidystick"));
    QCoreApplication::setApplicationVersion(QStringLiteral(TIDYSTICK_VERSION));
    QGuiApplication::setApplicationDisplayName(QStringLiteral("Tidystick"));
    QGuiApplication::setDesktopFileName(QStringLiteral("tidystick"));
    QGuiApplication::setWindowIcon(tidystick::app_icon());
    tidystick::install_translations(*QCoreApplication::instance(), tidystick::messages_locale_from_environment());
    tidystick::SystemDrives drives;
    tidystick::MainWindow window(drives);
    window.show();
    const int status = QCoreApplication::exec();
    // The closed window leaves the screen now: its destruction waits for a reading that hangs on a failing drive.
    QGuiApplication::sync();
    return status;
}
