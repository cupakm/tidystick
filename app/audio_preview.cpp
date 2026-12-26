// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_preview.h"

#include "drive_texts.h"
#include "preview_file.h"

#include <QAudioOutput>
#include <QtAudio>
#include <QFile>
#include <QHBoxLayout>
#include <QIcon>
#include <QLibrary>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QSettings>
#include <QScopeGuard>
#include <QSlider>
#include <QTemporaryFile>
#include <QStyle>

#include <unistd.h>

#include <fstream>
#include <set>
#include <string>

namespace tidystick {
namespace {

constexpr int position_steps = 1000;
constexpr int volume_steps = 100;
// The volume is kept next to the window's geometry.
constexpr QLatin1StringView volume_key("audio/volume");
constexpr float default_volume = 1.0F;
// AV_LOG_ERROR from libavutil/log.h: the decoder's chatter ("Input #0, ..." on every file opened) is at info level.
constexpr int decoder_log_level = 16;
// The fields of a /proc/self/maps line before the path: address, rights, offset, device, inode.
constexpr int maps_fields_before_path = 5;

// The theme's icon for the name, or the style's own drawing when the theme holds none: Adwaita without the legacy
// icons has only the symbolic variants of these names, which fromTheme(name) does not find, and the buttons would be
// blank.
QIcon themed_media_icon(const QString& name, QStyle::StandardPixmap fallback, const QWidget* widget) {
    QIcon icon = QIcon::fromTheme(name);
    if (icon.isNull()) {
        icon = widget->style()->standardIcon(fallback, nullptr, widget);
    }
    return icon;
}

// The slider's value of a linear volume: the slider is logarithmic in loudness, so the change is spread over the
// whole way (Qt's own advice); the setting keeps the linear volume.
int volume_slider(float volume) {
    return qRound(QtAudio::convertVolume(volume, QtAudio::LinearVolumeScale, QtAudio::LogarithmicVolumeScale) *
                  volume_steps);
}

} // namespace

// The decoder behind the player prints every file it opens at info level; the app has no use for that on the
// console. The level is set through the libavutil the player's plugin has already loaded, so no library is linked
// for it. The plugin may load after the first file, and another copy with it, so every call looks for copies that are not
// silenced yet.
void quiet_the_decoder() {
    static std::set<std::string> silenced;
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        const std::size_t name_at = line.find("libavutil.so");
        if (name_at == std::string::npos) {
            continue;
        }
        // The path is the sixth field of a maps line, after the address, rights, offset, device and inode; the
        // inode is right-aligned, so the fields before the path end in padding spaces: skip them.
        std::size_t field_at = 0;
        for (int field = 0; field < maps_fields_before_path; ++field) {
            field_at = line.find(' ', field_at);
            if (field_at == std::string::npos) {
                break;
            }
            ++field_at;
        }
        const std::size_t path_at = line.find_first_not_of(' ', field_at);
        if (path_at == std::string::npos) {
            continue;
        }
        // Every loaded copy gets the level: more than one libavutil may be in the process, and the decoder's is
        // not necessarily the first in the maps.
        const std::string path = line.substr(path_at);
        if (silenced.contains(path)) {
            continue;
        }
        QLibrary avutil(QString::fromStdString(path));
        if (!avutil.load()) {
            continue;
        }
        using SetLevel = void (*)(int);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): a C function pointer from dlsym-style resolve
        const auto set_level = reinterpret_cast<SetLevel>(avutil.resolve("av_log_set_level"));
        if (set_level != nullptr) {
            set_level(decoder_log_level);
            silenced.insert(path);
        }
    }
}

// A click on the groove sets the value where it was clicked, not one page on; a drag sets it as it goes.
// In a named namespace for moc (Q_OBJECT); the NOLINT keeps clang-tidy's internal-linkage check quiet about it.
// NOLINTNEXTLINE(misc-use-internal-linkage)
class ClickSlider : public QSlider {
    Q_OBJECT

public:
    explicit ClickSlider(QWidget* parent) : QSlider(Qt::Horizontal, parent) {}

protected:
    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton) {
            setSliderDown(true);
            setValue(QStyle::sliderValueFromPosition(minimum(), maximum(), event->position().toPoint().x(), width()));
            event->accept();
            return;
        }
        QSlider::mousePressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        if (isSliderDown()) {
            setValue(QStyle::sliderValueFromPosition(minimum(), maximum(), event->position().toPoint().x(), width()));
            event->accept();
            return;
        }
        QSlider::mouseMoveEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent* event) override {
        if (isSliderDown()) {
            setSliderDown(false);
            event->accept();
            return;
        }
        QSlider::mouseReleaseEvent(event);
    }
};

AudioPreviewBar::AudioPreviewBar(QWidget* parent)
    : QWidget(parent),

      m_play(new QPushButton(themed_media_icon(QStringLiteral("media-playback-start"), QStyle::SP_MediaPlay, this),
                             {}, this)),
      m_rewind(new QPushButton(themed_media_icon(QStringLiteral("media-skip-backward"), QStyle::SP_MediaSkipBackward,
                                                 this),
                               {}, this)),
      m_position(new ClickSlider(this)),
      m_volume(new ClickSlider(this)),
      m_mute(new QPushButton(themed_media_icon(QStringLiteral("audio-volume-high"), QStyle::SP_MediaVolume, this),
                             {}, this)),
      m_title(new QLabel(this)),
      m_message(new QLabel(this)) {
    auto* layout = new QHBoxLayout(this);
    m_play->setObjectName(QStringLiteral("previewPlay"));
    m_play->setAccessibleName(tr("Play"));
    m_play->setToolTip(m_play->accessibleName());
    connect(m_play, &QPushButton::clicked, this, [this] {
        if (m_player == nullptr) {
            return;
        }
        if (m_player->playbackState() == QMediaPlayer::PlayingState) {
            m_player->pause();
        } else {
            play();
        }
    });
    m_rewind->setObjectName(QStringLiteral("previewRewind"));
    m_rewind->setAccessibleName(tr("Rewind"));
    m_rewind->setToolTip(m_rewind->accessibleName());
    connect(m_rewind, &QPushButton::clicked, this, [this] {
        if (m_player == nullptr) {
            return;
        }
        // Restart from the start instead of seeking to 0: a seek in an MP3 stream makes the decoder print
        // "Could not update timestamps for skipped samples"; the file given anew is read from its start cleanly, and
        // the player does not wait for a read that hangs.
        const bool was_to_play = is_to_play();
        load_file();
        m_setting_position = true;
        m_position->setValue(0);
        m_setting_position = false;
        if (was_to_play) {
            play();
        }
    });
    m_position->setObjectName(QStringLiteral("previewPosition"));
    m_position->setRange(0, position_steps);
    m_position->setAccessibleName(tr("Position"));
    m_position->setToolTip(m_position->accessibleName());
    m_title->setObjectName(QStringLiteral("previewTitle"));
    m_title->setTextFormat(Qt::PlainText);
    // A long title is cut by the window, it never widens it.
    m_title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_message->setObjectName(QStringLiteral("previewMessage"));
    m_message->setTextFormat(Qt::PlainText);
    m_message->hide();
    m_volume->setObjectName(QStringLiteral("previewVolume"));
    m_volume->setRange(0, volume_steps);
    m_volume->setAccessibleName(tr("Volume"));
    m_volume->setToolTip(m_volume->accessibleName());
    m_mute->setObjectName(QStringLiteral("previewMute"));
    connect(m_mute, &QPushButton::clicked, this, [this] {
        if (m_output == nullptr) {
            return;
        }
        if (m_volume_before_mute) {
            // Unmute: restore the volume from before the mute. The slider is set with its signals blocked, so the
            // restore writes the setting once and does not re-enter the volume change handler.
            m_output->setVolume(*m_volume_before_mute);
            QSettings().setValue(volume_key, *m_volume_before_mute);
            m_volume_before_mute.reset();
            m_volume->blockSignals(true);
            m_volume->setValue(volume_slider(m_output->volume()));
            m_volume->blockSignals(false);
        } else {
            // Mute: keep the volume, set the output to zero.
            m_volume_before_mute = m_output->volume();
            m_output->setVolume(0.0F);
        }
        update_mute_button();
    });
    layout->addWidget(m_play);
    layout->addWidget(m_rewind);
    layout->addWidget(m_position, 2);
    layout->addWidget(m_title, 1);
    layout->addWidget(m_message);
    layout->addWidget(m_volume, 1);
    layout->addWidget(m_mute);

    // The volume of the last time, read before the slider is connected, so that setting it writes nothing back.
    const float volume = QSettings().value(volume_key, default_volume).toFloat();
    m_volume->setValue(volume_slider(volume));
    connect(m_volume, &QSlider::valueChanged, this, [this](int value) {
        if (m_output == nullptr) {
            return;
        }
        const float perceived = static_cast<float>(value) / volume_steps;
        const float set = QtAudio::convertVolume(perceived, QtAudio::LogarithmicVolumeScale,
                                                  QtAudio::LinearVolumeScale);
        m_output->setVolume(set);
        // A manual change while muted unmutes.
        if (m_volume_before_mute) {
            m_volume_before_mute.reset();
            update_mute_button();
        }
        // While the slider is dragged, the volume is written once when the drag ends; a key or a setValue writes at once.
        if (!m_volume->isSliderDown()) {
            QSettings().setValue(volume_key, set);
        }
    });
    connect(m_volume, &QSlider::sliderReleased, this, [this] {
        // While muted the output's volume is the muted zero; a click that changed nothing must not persist it as the
        // volume to keep. A click that did change the value unmuted in the change handler and writes there.
        if (m_output != nullptr && !m_volume_before_mute) {
            QSettings().setValue(volume_key, m_output->volume());
        }
    });
    connect(m_position, &QSlider::valueChanged, this, [this](int value) { seek_to(value); });
    update_play_button();
    update_mute_button();
    setEnabled(false);
}

// The player is made at the first audio file, not at the window's: until then the multimedia plugin is not loaded,
// and its probing prints nothing on the console at startup.
void AudioPreviewBar::ensure_player() {
    if (m_player != nullptr) {
        return;
    }
    // Loading the plugin probes the hardware and the libraries print the probing straight to stderr (libvdpau,
    // pipewire's libspa), past any log level: capture that window and drop it. A file that cannot be played is
    // said in the bar through QMediaPlayer::errorOccurred, not on the console.
    const int console = dup(STDERR_FILENO);
    QTemporaryFile captured;
    const bool capturing = console >= 0 && captured.open();
    if (capturing) {
        dup2(captured.handle(), STDERR_FILENO);
    }
    // fd 2 is process-wide, so the window is only the two constructions; the guard restores it even on a throw.
    const auto restore_console = qScopeGuard([console, capturing] {
        if (capturing) {
            dup2(console, STDERR_FILENO);
        }
        if (console >= 0) {
            ::close(console);
        }
    });
    m_player = new QMediaPlayer(this);
    m_output = new QAudioOutput(this);
    m_player->setAudioOutput(m_output);
    // The plugin has mapped its libavutil now; preview() silences it (and any copy mapped later) per file.
    const float volume = QSettings().value(volume_key, default_volume).toFloat();
    m_output->setVolume(volume);
    connect(m_player, &QMediaPlayer::positionChanged, this, [this](qint64 position) {
        if (!m_position->isSliderDown() && duration() > 0) {
            m_setting_position = true;
            m_position->setValue(static_cast<int>(position * position_steps / duration()));
            m_setting_position = false;
        }
    });
    connect(m_player, &QMediaPlayer::playbackStateChanged, this,
            [this](QMediaPlayer::PlaybackState state) {
                update_play_button();
                if (state == QMediaPlayer::PlayingState) {
                    m_message->hide();
                }
            });
    connect(m_player, &QMediaPlayer::mediaStatusChanged, this, [this](QMediaPlayer::MediaStatus status) {
        if (status != QMediaPlayer::LoadingMedia) {
            m_plays_once_loaded = false;
        }
    });
    // A file no plugin can decode says so in the bar instead of leaving Play pressed on nothing.
    connect(m_player, &QMediaPlayer::errorOccurred, this, [this](QMediaPlayer::Error, const QString&) {
        m_message->setText(tr("Cannot play this file"));
        m_message->show();
    });
}

AudioPreviewBar::~AudioPreviewBar() {
    stop();
}

void AudioPreviewBar::load_file() {
    let_go_of_file();
    m_file = new PreviewFile(m_source, this);
    // It begins once the read of the file before has ended: a failing drive gets one at a time.
    m_reader.start(m_file->reading());
    m_player->setSourceDevice(m_file, QUrl::fromLocalFile(QFile::decodeName(m_source.c_str())));
}

void AudioPreviewBar::play() {
    m_plays_once_loaded = m_player->mediaStatus() == QMediaPlayer::LoadingMedia;
    m_player->play();
}

bool AudioPreviewBar::is_to_play() const {
    return playback_state() == QMediaPlayer::PlayingState || m_plays_once_loaded;
}

void AudioPreviewBar::let_go_of_file() {
    if (m_file == nullptr) {
        return;
    }
    m_file->let_go();
    m_reader.drop();
    // The player holds it until it has another one.
    m_file->deleteLater();
    m_file = nullptr;
}

void AudioPreviewBar::preview(const std::filesystem::path& source, const QString& title) {
    if (source.empty()) {
        stop();
        return;
    }
    ensure_player();
    quiet_the_decoder();
    setEnabled(true);
    if (m_source == source) {
        // The message stays: "Cannot play this file" does not vanish while the file is still chosen.
        m_title->setText(title);
        m_title->setToolTip(plain_tool_tip(title));
        return;
    }
    // One preview at a time; what was playing goes on with the new file.
    const bool was_to_play = is_to_play();
    m_source = source;
    load_file();
    m_title->setText(title);
    m_title->setToolTip(plain_tool_tip(title));
    m_setting_position = true;
    m_position->setValue(0);
    m_setting_position = false;
    m_message->hide();
    if (was_to_play) {
        play();
    }
}

void AudioPreviewBar::pause() {
    if (is_to_play()) {
        m_plays_once_loaded = false;
        m_player->pause();
    }
}

void AudioPreviewBar::stop() {
    if (m_player == nullptr) {
        return;
    }
    // Let go at once, not when the player is next given one, so that no file of the drive stays open for an eject.
    let_go_of_file();
    m_player->setSource(QUrl());
    m_message->hide();
    m_source.clear();
    m_title->clear();
    setEnabled(false);
}

QUrl AudioPreviewBar::source() const {
    return m_player == nullptr ? QUrl() : m_player->source();
}

QMediaPlayer::PlaybackState AudioPreviewBar::playback_state() const {
    return m_player == nullptr ? QMediaPlayer::StoppedState : m_player->playbackState();
}

qint64 AudioPreviewBar::position() const {
    return m_player == nullptr ? 0 : m_player->position();
}

qint64 AudioPreviewBar::duration() const {
    return m_player == nullptr ? 0 : m_player->duration();
}

float AudioPreviewBar::output_volume() const {
    return m_output == nullptr ? QSettings().value(volume_key, default_volume).toFloat() : m_output->volume();
}

void AudioPreviewBar::seek_to(int value) {
    if (m_player == nullptr || m_setting_position || duration() <= 0) {
        return;
    }
    m_player->setPosition(static_cast<qint64>(value) * duration() / position_steps);
}

void AudioPreviewBar::update_play_button() {
    const bool playing = playback_state() == QMediaPlayer::PlayingState;
    m_play->setIcon(themed_media_icon(playing ? QStringLiteral("media-playback-pause")
                                             : QStringLiteral("media-playback-start"),
                                      playing ? QStyle::SP_MediaPause : QStyle::SP_MediaPlay, this));
    const QString name = playing ? tr("Pause") : tr("Play");
    m_play->setAccessibleName(name);
    m_play->setToolTip(name);
}

void AudioPreviewBar::update_mute_button() {
    const bool muted = m_volume_before_mute.has_value();
    m_mute->setIcon(themed_media_icon(muted ? QStringLiteral("audio-volume-muted")
                                           : QStringLiteral("audio-volume-high"),
                                     muted ? QStyle::SP_MediaVolumeMuted : QStyle::SP_MediaVolume, this));
    const QString name = muted ? tr("Unmute") : tr("Mute");
    m_mute->setAccessibleName(name);
    m_mute->setToolTip(name);
}

} // namespace tidystick

#include "audio_preview.moc"
