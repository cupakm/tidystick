// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Listening to the test's own sound server (tests/silent_audio.py): the tests that play audio run against a server of
// their own with one output that plays nothing, and this records what reaches that output (through its monitor), so
// that a test can tell sound from silence and the tone of the test file from anything else. The program under test
// is led to the server by the environment the script starts it with; with no such environment the only server it could
// reach is the user's own, so a test that plays refuses to run (`on_the_test_server`).
#pragma once

#include <QByteArray>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTest>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <span>
#include <vector>

namespace tidystick::tests {

// The variable silent_audio.py sets: the name of the test's silent output.
inline constexpr auto sink_variable = "TIDYSTICK_TEST_SOUND_SINK";
// What is heard is recorded as 16-bit stereo at this rate; the server converts what the player writes.
inline constexpr int recorded_rate = 48'000;
inline constexpr int recorded_channels = 2;
inline constexpr std::size_t sample_bytes = 2;
inline constexpr std::size_t frame_bytes = recorded_channels * sample_bytes;
inline constexpr double full_scale = 32768.0;
inline constexpr int milliseconds_per_second = 1000;
inline constexpr int byte_bits = 8;
// How long the recorder may take to end when asked to.
inline constexpr int recorder_end_milliseconds = 2000;

// Whether the process is led to the test's own server. A test that plays sound checks this first and fails, never
// skips, when it is not: a skip would let a run on the user's own server pass.
[[nodiscard]] inline bool on_the_test_server() {
    return qEnvironmentVariableIsSet(sink_variable) && qEnvironmentVariableIsSet("PULSE_SERVER") &&
           qEnvironmentVariableIsSet("PIPEWIRE_RUNTIME_DIR") && !qEnvironmentVariableIsSet("PIPEWIRE_REMOTE");
}
inline constexpr auto refusal =
    "this test plays sound and runs only on the test's own sound server: start it through write_on_images.py or "
    "privacy_check.py (tests/silent_audio.py)";

// A recording of what reaches the test's output, from construction on: PipeWire's own recorder (pw-cat) on the monitor
// of the output, which the test program reaches through the same environment as its player. The server runs for the test
// alone, so the recorder is the only other client. Frames are counted from the start; a mark is a frame count.
class SoundMonitor : public QObject {
public:
    explicit SoundMonitor(QObject* parent = nullptr) : QObject(parent) {
        using namespace Qt::StringLiterals;
        const QString sink = QString::fromLocal8Bit(qgetenv(sink_variable));
        const QStringList arguments{u"--record"_s,
                                    u"--raw"_s,
                                    u"--format"_s,
                                    u"s16"_s,
                                    u"--rate"_s,
                                    QString::number(recorded_rate),
                                    u"--channels"_s,
                                    QString::number(recorded_channels),
                                    u"--target"_s,
                                    sink,
                                    u"-P"_s,
                                    u"stream.capture.sink=true"_s,
                                    u"-"_s};
        m_recorder.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        connect(&m_recorder, &QProcess::readyReadStandardOutput, this, [this] { take(m_recorder.readAllStandardOutput()); });
        m_recorder.start(u"pw-cat"_s, arguments, QIODevice::ReadOnly);
        if (!m_recorder.waitForStarted()) {
            m_problem = u"the recorder pw-cat does not start: "_s + m_recorder.errorString();
        }
    }

    SoundMonitor(const SoundMonitor&) = delete;
    SoundMonitor& operator=(const SoundMonitor&) = delete;

    ~SoundMonitor() override {
        m_recorder.terminate();
        if (!m_recorder.waitForFinished(recorder_end_milliseconds)) {
            m_recorder.kill();
            m_recorder.waitForFinished(recorder_end_milliseconds);
        }
    }

    // Empty when the recording runs.
    [[nodiscard]] const QString& problem() const { return m_problem; }

    // The frames heard so far.
    [[nodiscard]] qint64 mark() const { return static_cast<qint64>(m_left.size()); }

    // The root mean square, 0 to 1, of the left channel from a mark to now; 0 when nothing arrived since.
    [[nodiscard]] double level_since(qint64 mark_frame) const {
        const auto samples = left_since(mark_frame);
        if (samples.empty()) {
            return 0;
        }
        return std::sqrt(mean_square(samples));
    }

    // The share, 0 to 1, of the power since a mark that is the pure tone of that frequency (a Goertzel filter): about 1
    // for the test file's sine, far less for noise or another tone; 0 for silence.
    [[nodiscard]] double tone_share_since(qint64 mark_frame, double frequency) const {
        const auto samples = left_since(mark_frame);
        const double power = mean_square(samples);
        if (samples.empty() || power <= 0) {
            return 0;
        }
        const double step = 2 * std::numbers::pi * frequency / recorded_rate;
        double cosine_sum = 0;
        double sine_sum = 0;
        for (std::size_t index = 0; index < samples.size(); ++index) {
            const double phase = step * static_cast<double>(index);
            cosine_sum += samples[index] * std::cos(phase);
            sine_sum += samples[index] * std::sin(phase);
        }
        // A sine of amplitude A over N samples gives (N A / 2)^2 here, and its mean square is A^2 / 2.
        const auto count = static_cast<double>(samples.size());
        const double tone_power = 2 * (cosine_sum * cosine_sum + sine_sum * sine_sum) / (count * count);
        return tone_power / power;
    }

private:
    // Keeps the left channel of the frames that came whole; a frame cut by the read waits for the rest.
    void take(const QByteArray& chunk) {
        m_partial += chunk;
        const auto bytes = std::as_bytes(std::span(m_partial.constData(), static_cast<std::size_t>(m_partial.size())));
        const std::size_t whole = bytes.size() / frame_bytes * frame_bytes;
        for (std::size_t frame = 0; frame < whole; frame += frame_bytes) {
            // Little-endian 16 bits, the left channel first.
            const auto value = static_cast<qint16>(std::to_integer<unsigned>(bytes[frame]) |
                                                   (std::to_integer<unsigned>(bytes[frame + 1]) << byte_bits));
            m_left.push_back(static_cast<double>(value) / full_scale);
        }
        m_partial.remove(0, static_cast<qsizetype>(whole));
    }

    // The left channel's samples from a mark, scaled to -1 .. 1.
    [[nodiscard]] std::span<const double> left_since(qint64 mark_frame) const {
        return std::span(m_left).subspan(static_cast<std::size_t>(std::min<qint64>(mark_frame, mark())));
    }

    [[nodiscard]] static double mean_square(std::span<const double> samples) {
        double sum = 0;
        for (const double sample : samples) {
            sum += sample * sample;
        }
        return samples.empty() ? 0 : sum / static_cast<double>(samples.size());
    }

    QProcess m_recorder;
    // The left channel heard so far, and the bytes of a frame not yet whole.
    std::vector<double> m_left;
    QByteArray m_partial;
    QString m_problem;
};

} // namespace tidystick::tests
