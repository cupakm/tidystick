// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "conversion_settings.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLocale>
#include <QPushButton>
#include <QSettings>
#include <QTabWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <utility>

namespace tidystick {
namespace {

// In the order of conversion_targets.
constexpr QLatin1StringView mp3_key("conversion/mp3");
constexpr QLatin1StringView aac_key("conversion/aac");
constexpr QLatin1StringView vorbis_key("conversion/vorbis");
constexpr QLatin1StringView flac_key("conversion/flac");
constexpr QLatin1StringView wav_key("conversion/wav");
constexpr QLatin1StringView alac_key("conversion/alac");
constexpr std::array keys{mp3_key, aac_key, vorbis_key, flac_key, wav_key, alac_key};
static_assert(keys.size() == conversion_targets.size());

// A format's settings as one line of the file: "rate=44100 bits=16 kilobits=256 variable=0 quality=0 compression=8".
constexpr QLatin1StringView rate_name("rate");
constexpr QLatin1StringView bits_name("bits");
constexpr QLatin1StringView kilobits_name("kilobits");
constexpr QLatin1StringView variable_name("variable");
constexpr QLatin1StringView quality_name("quality");
constexpr QLatin1StringView compression_name("compression");
constexpr int text_width_characters = 60;
constexpr double hertz_a_kilohertz = 1000.0;
constexpr int kilohertz_digits = 4;

QString text_of(const FormatSettings& settings) {
    return QStringLiteral("%1=%2 %3=%4 %5=%6 %7=%8 %9=%10 %11=%12")
        .arg(rate_name).arg(settings.sample_rate)
        .arg(bits_name).arg(settings.bits)
        .arg(kilobits_name).arg(settings.kilobits)
        .arg(variable_name).arg(settings.variable ? 1 : 0)
        .arg(quality_name).arg(settings.quality)
        .arg(compression_name).arg(settings.compression);
}

// Only what the format offers; anything else keeps the default.
FormatSettings settings_of(AudioFormat target, const QString& text) {
    FormatSettings settings = default_settings(target);
    const int highest_quality = target == AudioFormat::mp3 ? lowest_mp3_quality : best_vorbis_quality;
    const QStringList pairs = text.split(u' ', Qt::SkipEmptyParts);
    for (const QString& pair : pairs) {
        const QStringList parts = pair.split(u'=');
        bool number = false;
        const int value = parts.size() == 2 ? parts.at(1).toInt(&number) : 0;
        if (!number) {
            continue;
        }
        const QString& name = parts.at(0);
        if (name == rate_name && (value == as_source || std::ranges::contains(offered_rates(target), value))) {
            settings.sample_rate = value;
        } else if (name == bits_name && (value == as_source || std::ranges::contains(offered_bits, value))) {
            settings.bits = value;
        } else if (name == kilobits_name && std::ranges::contains(offered_kilobits, value)) {
            settings.kilobits = value;
        } else if (name == variable_name && (value == 0 || value == 1)) {
            settings.variable = value == 1;
        } else if (name == quality_name && value >= 0 && value <= highest_quality) {
            settings.quality = value;
        } else if (name == compression_name && value >= 0 && value <= highest_flac_compression) {
            settings.compression = value;
        }
    }
    return settings;
}

QComboBox* choices(QWidget* parent, const std::vector<std::pair<QString, int>>& items, int chosen) {
    auto* box = new QComboBox(parent);
    for (const auto& [text, value] : items) {
        box->addItem(text, value);
    }
    box->setCurrentIndex(std::max(0, box->findData(chosen)));
    return box;
}

int chosen(const QComboBox* box, int otherwise) {
    return box == nullptr ? otherwise : box->currentData().toInt();
}

} // namespace

ConversionSettings read_conversion_settings() {
    const QSettings file;
    ConversionSettings settings;
    for (std::size_t at = 0; at < keys.size(); ++at) {
        settings.formats.at(at) = settings_of(conversion_targets.at(at), file.value(keys.at(at)).toString());
    }
    return settings;
}

void save_conversion_settings(const ConversionSettings& settings) {
    QSettings file;
    for (std::size_t at = 0; at < keys.size(); ++at) {
        file.setValue(keys.at(at), text_of(settings.formats.at(at)));
    }
}

ConversionDialog::ConversionDialog(const ConversionSettings& settings, QWidget* parent) : QDialog(parent) {
    setWindowTitle(tr("Conversion settings"));
    auto* layout = new QVBoxLayout(this);
    auto* tabs = new QTabWidget(this);
    tabs->setObjectName(QStringLiteral("formats"));
    for (std::size_t at = 0; at < conversion_targets.size(); ++at) {
        const AudioFormat target = conversion_targets.at(at);
        tabs->addTab(make_page(target, settings.of(target), m_pages.at(at)), audio_format_name(target));
    }
    layout->addWidget(tabs);
    auto* note = new QLabel(tr("A setting only lowers: an audio file is never written with a higher sample rate or more "
                               "bits than it has. The settings apply to every audio file converted to the format, and "
                               "the file on this computer is never changed."),
                            this);
    note->setWordWrap(true);
    layout->addWidget(note);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
    QPushButton* use = buttons->addButton(tr("&Use"), QDialogButtonBox::AcceptRole);
    use->setDefault(true);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
    setMinimumWidth(fontMetrics().averageCharWidth() * text_width_characters);
}

QWidget* ConversionDialog::make_page(AudioFormat target, const FormatSettings& settings, Page& page) {
    auto* widget = new QWidget(this);
    auto* form = new QFormLayout(widget);
    const auto add = [form, widget](const QString& label, QComboBox* box) {
        auto* text = new QLabel(label, widget);
        text->setBuddy(box);
        form->addRow(text, box);
    };
    if (target == AudioFormat::mp3) {
        page.kind = choices(widget,
                            {{tr("Constant: every player shows the right length"), 0},
                             {tr("Variable: smaller files, some old players show a wrong length"), 1}},
                            settings.variable ? 1 : 0);
        add(tr("&Bit rate:"), page.kind);
    }
    if (target == AudioFormat::mp3 || target == AudioFormat::aac) {
        std::vector<std::pair<QString, int>> items;
        items.reserve(offered_kilobits.size());
        for (const int kilobits : offered_kilobits) {
            items.emplace_back(tr("%1 kbit/s").arg(kilobits), kilobits);
        }
        page.kilobits = choices(widget, items, settings.kilobits);
        add(target == AudioFormat::mp3 ? tr("Co&nstant bit rate:") : tr("&Bit rate:"), page.kilobits);
    }
    if (target == AudioFormat::mp3 || target == AudioFormat::ogg_vorbis) {
        const bool mp3 = target == AudioFormat::mp3;
        const int best = mp3 ? 0 : best_vorbis_quality;
        const int worst = mp3 ? lowest_mp3_quality : 0;
        std::vector<std::pair<QString, int>> items;
        for (int quality = best; mp3 ? quality <= worst : quality >= worst; quality += mp3 ? 1 : -1) {
            const QString number = mp3 ? QStringLiteral("V%1").arg(quality) : QString::number(quality);
            items.emplace_back(quality == best    ? tr("%1 (the best)").arg(number)
                               : quality == worst ? tr("%1 (the smallest)").arg(number)
                                                  : number,
                               quality);
        }
        page.quality = choices(widget, items, settings.quality);
        add(mp3 ? tr("&Variable quality:") : tr("&Quality:"), page.quality);
    }
    if (target == AudioFormat::mp3) {
        const auto follow = [&page] {
            const bool variable = page.kind->currentData().toInt() == 1;
            page.kilobits->setEnabled(!variable);
            page.quality->setEnabled(variable);
        };
        connect(page.kind, &QComboBox::currentIndexChanged, this, follow);
        follow();
    }
    if (is_lossless_target(target)) {
        std::vector<std::pair<QString, int>> items{{tr("As the file"), as_source}};
        for (const int bits : offered_bits) {
            items.emplace_back(tr("%1 bit").arg(bits), bits);
        }
        page.bits = choices(widget, items, settings.bits);
        add(tr("Bit &depth:"), page.bits);
    }
    if (target == AudioFormat::flac) {
        std::vector<std::pair<QString, int>> items;
        for (int level = highest_flac_compression; level >= 0; --level) {
            items.emplace_back(level == highest_flac_compression ? tr("%1 (the smallest file, the slowest)").arg(level)
                               : level == 0                      ? tr("%1 (the fastest)").arg(level)
                                                                 : QString::number(level),
                               level);
        }
        page.compression = choices(widget, items, settings.compression);
        add(tr("C&ompression:"), page.compression);
    }
    std::vector<std::pair<QString, int>> rates{{tr("As the file"), as_source}};
    for (const int rate : offered_rates(target)) {
        rates.emplace_back(tr("%1 kHz").arg(QLocale().toString(rate / hertz_a_kilohertz, 'g', kilohertz_digits)), rate);
    }
    page.rate = choices(widget, rates, settings.sample_rate);
    add(tr("&Sample rate:"), page.rate);
    return widget;
}

ConversionSettings ConversionDialog::settings() const {
    ConversionSettings settings;
    for (std::size_t at = 0; at < conversion_targets.size(); ++at) {
        const Page& page = m_pages.at(at);
        FormatSettings& format = settings.formats.at(at);
        format.sample_rate = chosen(page.rate, format.sample_rate);
        format.bits = chosen(page.bits, format.bits);
        format.kilobits = chosen(page.kilobits, format.kilobits);
        format.variable = chosen(page.kind, format.variable ? 1 : 0) == 1;
        format.quality = chosen(page.quality, format.quality);
        format.compression = chosen(page.compression, format.compression);
    }
    return settings;
}

} // namespace tidystick
