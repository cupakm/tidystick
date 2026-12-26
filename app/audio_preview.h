// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "background.h"

#include <QMediaPlayer>
#include <QUrl>
#include <QWidget>

#include <filesystem>
#include <future>
#include <optional>

class QAudioOutput;
class QLabel;
class QPushButton;
class QSlider;

namespace tidystick {

class PreviewFile;

// Sets the ffmpeg decoder's log level to errors through every libavutil the process has loaded (more may be mapped
// later, when the player's plugin loads; the per-file call in the preview silences those too).
void quiet_the_decoder();


// The bar at the bottom of the window: play/pause, a position slider to seek with, a volume slider, and the title.
// Always visible; disabled when no audio file is chosen. One preview at a time; it plays the file where it can be
// read now, not a copy of it. A read that hangs, as on a failing drive, holds up nothing here; only the destruction waits
// for it.
class AudioPreviewBar : public QWidget {
    Q_OBJECT

public:
    explicit AudioPreviewBar(QWidget* parent = nullptr);
    ~AudioPreviewBar() override;
    Q_DISABLE_COPY_MOVE(AudioPreviewBar)

    // Shows the file and enables the controls; the same file again only takes the new title. An empty source
    // disables the controls and stops.
    void preview(const std::filesystem::path& source, const QString& title);
    void stop();
    // Ready once every file it has let go is closed: after stop() none stays open. It never comes while one is shown.
    [[nodiscard]] std::shared_future<void> files_closed() const { return m_reader.ended(); }
    // Pauses what plays; the file, its place and the controls stay.
    void pause();

    [[nodiscard]] QUrl source() const;
    [[nodiscard]] QMediaPlayer::PlaybackState playback_state() const;
    [[nodiscard]] qint64 position() const;
    [[nodiscard]] qint64 duration() const;
    [[nodiscard]] float output_volume() const;

private:
    // Makes the player and the output at the first audio file, so the multimedia plugin loads then, not at startup.
    void ensure_player();
    // Gives the player the file from its start, whatever the player did with it or another one before.
    void load_file();
    // The player gets nothing more of its file, and so waits for no read of it when it stops.
    void let_go_of_file();
    void play();
    // It plays, or will once its file is loaded.
    [[nodiscard]] bool is_to_play() const;
    void seek_to(int value);
    void update_play_button();
    void update_mute_button();

    QMediaPlayer* m_player = nullptr;
    QAudioOutput* m_output = nullptr;
    QPushButton* m_play;
    QPushButton* m_rewind;
    QSlider* m_position;
    QSlider* m_volume;
    QPushButton* m_mute;
    QLabel* m_title;
    QLabel* m_message;
    std::filesystem::path m_source;
    // What the player reads m_source through, on the thread of m_reader.
    PreviewFile* m_file = nullptr;
    Background m_reader;
    // Play was asked for while the file loads: until it is loaded the player calls itself stopped.
    bool m_plays_once_loaded = false;
    // While the position slider is set from the player's position, its change is not a seek.
    bool m_setting_position = false;
    // The volume before muting, restored on unmute; none while not muted.
    std::optional<float> m_volume_before_mute;
};

} // namespace tidystick
