// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "audio_conversion.h"

#include <QDialog>

#include <array>

class QCheckBox;
class QComboBox;

namespace tidystick {

// The conversion settings of every format, one key a format in the settings file; a value that is missing or that the
// format does not offer is its default.
[[nodiscard]] ConversionSettings read_conversion_settings();
void save_conversion_settings(const ConversionSettings& settings);

// "Conversion settings…": a page a format, each with what it can be set to.
class ConversionDialog : public QDialog {
    Q_OBJECT

public:
    explicit ConversionDialog(const ConversionSettings& settings, QWidget* parent = nullptr);

    [[nodiscard]] ConversionSettings settings() const;

private:
    // The choices of one format's page; those it does not have stay null.
    struct Page {
        QComboBox* rate = nullptr;
        QComboBox* bits = nullptr;
        QComboBox* kilobits = nullptr;
        QComboBox* kind = nullptr;
        QComboBox* quality = nullptr;
        QComboBox* compression = nullptr;
    };

    QWidget* make_page(AudioFormat target, const FormatSettings& settings, Page& page);

    std::array<Page, conversion_targets.size()> m_pages;
};

} // namespace tidystick
