// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The conversion by ffmpeg, on the real files of every format in tests/audio and on songs made here: each target and
// setting, read back by ffprobe and TagLib. Without ffmpeg and ffprobe the conversions are skipped.
#include "audio_conversion.h"
#include "file_size_limit.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QtEndian>

#include <taglib/apetag.h>
#include <taglib/fileref.h>
#include <taglib/id3v2tag.h>
#include <taglib/mpegfile.h>
#include <taglib/tpropertymap.h>
#include <taglib/tstringlist.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstring>
#include <fstream>
#include <future>
#include <optional>
#include <span>
#include <sstream>
#include <stop_token>
#include <string_view>
#include <thread>

#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace Qt::StringLiterals;
using namespace std::string_literals;
using namespace tidystick;
namespace fs = std::filesystem;

namespace {

constexpr int cd_rate = 44'100;
constexpr int dvd_rate = 48'000;
constexpr int rate_88 = 88'200;
constexpr int rate_96 = 96'000;
constexpr int rate_176 = 176'400;
constexpr int rate_192 = 192'000;
constexpr int odd_rate = 37'800;
constexpr int unknown_rate = 0;
constexpr int rate_32 = 32'000;
constexpr int cd_bits = 16;
constexpr int studio_bits = 24;
constexpr int float_bits = 32;
constexpr int low_bits = 8;
constexpr int low_kilobits = 128;
constexpr int low_vorbis_quality = 2;
constexpr int fastest_flac = 0;
// Long enough that FLAC's levels differ in size on noise.
constexpr int noise_seconds = 3;
constexpr std::uintmax_t song_seconds = 1;
constexpr std::uintmax_t source_bytes = 12'345;
constexpr int stereo = 2;
// One second: CD audio (44.1 kHz, 16 bits, stereo) is 176,400 bytes; 256 kbit/s are 32,000, 128 kbit/s 16,000.
constexpr std::uintmax_t cd_second_bytes = 176'400;
constexpr std::uintmax_t second_bytes_at_256 = 32'000;
constexpr std::uintmax_t second_bytes_at_128 = 16'000;
// Ogg Vorbis at quality 6 is about 192 kbit/s, MP3 at the best variable rate 245.
constexpr std::uintmax_t vorbis_second_bytes = 24'000;
constexpr std::uintmax_t mp3_variable_second_bytes = 30'625;
constexpr int picture_side = 16;
constexpr int process_timeout_ms = 60'000;
constexpr int id3_version_byte = 3;
constexpr int id3_header_bytes = 10;
constexpr int id3v23 = 3;
// A folder a killed run left: no process has the number of the kernel's own limit (pid_max at most 4194304).
constexpr std::string_view killed_run_folder = "write-4194304-abcdef";
constexpr std::size_t id3_frame_header_bytes = 10;
// Above the most a source's tags may hand out for copying its pictures.
constexpr std::size_t huge_picture_bytes = std::size_t{65} << 20U;
constexpr unsigned int syncsafe_bits = 7;
constexpr unsigned int syncsafe_mask = 0x7f;
constexpr int syncsafe_bytes = 4;
constexpr unsigned int byte_bits = 8;
constexpr unsigned int byte_mask = 0xff;
const QString title = u"Prší, prší"_s;
// tests/audio/tone.flac, which the damaged songs are made of; short enough for a run, long beside the tolerance.
constexpr std::chrono::milliseconds tone_length{10'000};
// How far the length of a sound song's copy may be off; the most measured is in core/audio_conversion.cpp.
constexpr std::chrono::milliseconds copy_tolerance{250};
constexpr int heard_rate = 8'000;
constexpr int milliseconds_a_second = 1000;
// Of the parts of a joined Ogg file. ffmpeg complains of a second part, though it reads it, when that is above some 64 KB.
constexpr int long_part_seconds = 10;
constexpr int short_part_seconds = 6;
constexpr int late_start_seconds = 2;
// The most a WAV can be, and what tests/audio/cbr.mp3, of five seconds, decodes to at heard_rate.
constexpr std::uintmax_t most_wav_bytes = UINT32_MAX;
constexpr int heard_samples_of_cbr = 5 * heard_rate;
constexpr int long_sleep_seconds = 300;
// Of a stand-in for ffmpeg that a stop is to end: longer than end_timeout_ms, yet no long wait when it does not.
constexpr int short_sleep_seconds = 10;
constexpr std::chrono::milliseconds look_step{20};
constexpr int connection_wait_ms = 50;
constexpr int missing_samples = heard_rate / 2;
// How far the level of a lossy copy's channel may be from the source's. No sound at all counts as this level.
constexpr double level_tolerance_db = 1.0;
constexpr double silence_db = -200.0;
constexpr double db_a_tenfold = 20.0;
constexpr pid_t first_process = 1;
constexpr int end_timeout_ms = 5'000;
constexpr char damage_byte = 'x';
// A cover of noise, which no format makes small: some hundred thousand bytes.
constexpr int noisy_picture_side = 400;
// What a read error leaves of a song when it strikes at its end: far less than the tolerance is missing.
constexpr std::uintmax_t last_bytes = 500;
// At the song's rate far longer than the tolerance.
constexpr std::size_t padding_bytes = std::size_t{64} << 10U;
constexpr int most_flac_channels = 8;
constexpr int surround = 6;
// ALAC has one layout of three channels, and that is not the first ffmpeg takes for three.
constexpr int three_channels = 3;
constexpr fs::perms read_only_folder = fs::perms::owner_read | fs::perms::owner_exec;

// What ffprobe reads of a file's first audio stream, its tags and whether a picture is in it.
struct Probe {
    QString codec;
    int rate = 0;
    int bits = 0;
    bool picture = false;
    QString title;
};

bool has_tools() {
    return can_convert() && !QStandardPaths::findExecutable(u"ffprobe"_s).isEmpty();
}

bool run(const QString& program, const QStringList& arguments, QByteArray* output = nullptr) {
    QProcess process;
    process.start(program, arguments);
    if (!process.waitForFinished(process_timeout_ms) || process.exitStatus() != QProcess::NormalExit ||
        process.exitCode() != 0) {
        return false;
    }
    if (output != nullptr) {
        *output = process.readAllStandardOutput();
    }
    return true;
}

Probe probe(const fs::path& file) {
    QByteArray output;
    if (!run(u"ffprobe"_s, {u"-v"_s, u"error"_s, u"-show_streams"_s, u"-show_format"_s, u"-of"_s, u"json"_s,
                            QString::fromStdString(file.string())},
             &output)) {
        return {};
    }
    const QJsonObject json = QJsonDocument::fromJson(output).object();
    Probe found;
    const QJsonArray streams = json.value(u"streams"_s).toArray();
    for (const auto& value : streams) {
        const QJsonObject stream = value.toObject();
        if (stream.value(u"codec_type"_s).toString() == u"video"_s) {
            found.picture = true;
            continue;
        }
        if (stream.value(u"codec_type"_s).toString() != u"audio"_s || !found.codec.isEmpty()) {
            continue;
        }
        found.codec = stream.value(u"codec_name"_s).toString();
        found.rate = stream.value(u"sample_rate"_s).toString().toInt();
        const int raw = stream.value(u"bits_per_raw_sample"_s).toString().toInt();
        found.bits = raw > 0 ? raw : stream.value(u"bits_per_sample"_s).toInt();
        const QJsonObject tags = stream.value(u"tags"_s).toObject();
        for (auto tag = tags.begin(); tag != tags.end(); ++tag) {
            if (tag.key().compare(u"title"_s, Qt::CaseInsensitive) == 0) {
                found.title = tag.value().toString();
            }
        }
    }
    const QJsonObject tags = json.value(u"format"_s).toObject().value(u"tags"_s).toObject();
    for (auto tag = tags.begin(); tag != tags.end(); ++tag) {
        if (tag.key().compare(u"title"_s, Qt::CaseInsensitive) == 0) {
            found.title = tag.value().toString();
        }
    }
    return found;
}

QString codec_of(AudioFormat target, int bits) {
    switch (target) {
    case AudioFormat::mp3:
        return u"mp3"_s;
    case AudioFormat::aac:
        return u"aac"_s;
    case AudioFormat::ogg_vorbis:
        return u"vorbis"_s;
    case AudioFormat::flac:
        return u"flac"_s;
    case AudioFormat::wav:
        return bits == studio_bits ? u"pcm_s24le"_s : u"pcm_s16le"_s;
    case AudioFormat::alac:
        return u"alac"_s;
    case AudioFormat::unknown:
    case AudioFormat::mp2:
    case AudioFormat::opus:
    case AudioFormat::speex:
    case AudioFormat::wma:
    case AudioFormat::aiff:
    case AudioFormat::ape:
    case AudioFormat::musepack:
    case AudioFormat::wavpack:
        break;
    }
    return {};
}

bool has_picture(const fs::path& file) {
    const TagLib::FileRef reader(file.c_str(), false);
    return !reader.isNull() && !reader.complexProperties("PICTURE").isEmpty();
}

// Some builds of ffmpeg lack the decoder of AAC in LATM (Fedora's ffmpeg-free): such a song is then left out.
bool decodes(const QString& name) {
    static const QString latm = u"latm.aac"_s;
    static const bool decodes_latm = [] {
        QByteArray decoders;
        return run(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-decoders"_s}, &decoders) && decoders.contains(" aac_latm ");
    }();
    return !name.endsWith(latm) || decodes_latm;
}

// The sound of a file decoded to its end, whatever its header says.
std::chrono::milliseconds heard(const fs::path& file) {
    QByteArray samples;
    if (!run(u"ffmpeg"_s, {u"-nostdin"_s, u"-v"_s, u"quiet"_s, u"-i"_s, QString::fromStdString(file.string()), u"-map"_s,
                           u"0:a:0"_s, u"-af"_s, u"pan=mono|c0=c0"_s, u"-ar"_s, QString::number(heard_rate), u"-c:a"_s,
                           u"pcm_u8"_s, u"-f"_s, u"u8"_s, u"pipe:1"_s},
             &samples)) {
        return {};
    }
    return std::chrono::milliseconds(samples.size() * milliseconds_a_second / heard_rate);
}

// Halves the big-endian number of four bytes at `at`.
void halve_number(std::string& bytes, std::size_t at) {
    const std::span<char> place = std::span(bytes).subspan(at, sizeof(quint32));
    qToBigEndian(qFromBigEndian<quint32>(place.data()) / 2, place.data());
}

bool lasts(const fs::path& file, std::chrono::milliseconds length) {
    return std::chrono::abs(heard(file) - length) <= copy_tolerance;
}

// All the samples of a file, 32 bits each, channel by channel.
QByteArray samples_of(const fs::path& file) {
    QByteArray samples;
    [&] { QVERIFY(run(u"ffmpeg"_s, {u"-nostdin"_s, u"-v"_s, u"error"_s, u"-i"_s, QString::fromStdString(file.string()), u"-map"_s,
                                    u"0:a:0"_s, u"-c:a"_s, u"pcm_s32le"_s, u"-f"_s, u"s32le"_s, u"pipe:1"_s},
                      &samples)); }();
    return samples;
}

// The mean level of each of two channels, in dB of a whole number's range.
std::array<double, stereo> levels_of(const QByteArray& samples) {
    std::array<double, stereo> squares{};
    const qsizetype count = samples.size() / static_cast<qsizetype>(sizeof(qint32));
    for (qsizetype at = 0; at < count; ++at) {
        const auto bytes = std::span(samples).subspan(static_cast<std::size_t>(at) * sizeof(qint32), sizeof(qint32));
        const double sample = qFromLittleEndian<qint32>(bytes.data()) / static_cast<double>(std::numeric_limits<qint32>::max());
        squares.at(static_cast<std::size_t>(at % stereo)) += sample * sample;
    }
    std::array<double, stereo> levels{};
    std::ranges::transform(squares, levels.begin(), [count](double sum) {
        return sum > 0 ? db_a_tenfold * std::log10(std::sqrt(sum * stereo / static_cast<double>(count))) : silence_db;
    });
    return levels;
}

// A server on a free port of this computer, which nothing but it can reach.
class LocalServer {
public:
    LocalServer() : m_socket(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof(address);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): the sockets' way
        auto* const any = reinterpret_cast<sockaddr*>(&address);
        if (bind(m_socket, any, size) == 0 && listen(m_socket, SOMAXCONN) == 0 && getsockname(m_socket, any, &size) == 0) {
            m_port = ntohs(address.sin_port);
        }
    }
    ~LocalServer() { close(m_socket); }
    LocalServer(const LocalServer&) = delete;
    LocalServer& operator=(const LocalServer&) = delete;
    LocalServer(LocalServer&&) = delete;
    LocalServer& operator=(LocalServer&&) = delete;

    // 0 when it could not be opened.
    [[nodiscard]] int port() const { return m_port; }

    // How many connections `action` makes; each is closed at once, so that nobody waits for an answer.
    template <typename Action>
    [[nodiscard]] int connections_during(Action action) const {
        const std::future<void> ended = std::async(std::launch::async, action);
        int connections = 0;
        const auto take = [&](int wait_ms) {
            pollfd waiting{.fd = m_socket, .events = POLLIN, .revents = 0};
            while (poll(&waiting, 1, wait_ms) > 0) {
                close(accept4(m_socket, nullptr, nullptr, SOCK_CLOEXEC));
                ++connections;
            }
        };
        while (ended.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            take(connection_wait_ms);
        }
        take(0);
        return connections;
    }

private:
    int m_socket;
    int m_port = 0;
};

enum class Reader : std::uint8_t { all, program_alone };

// While it lives, `file` cannot be read beyond its byte `from`: by this program and what it starts, or by it alone.
class ReadError {
public:
    ReadError(const fs::path& file, std::uintmax_t from, Reader reader = Reader::all) {
        qputenv("TIDYSTICK_BAD_FILE", QFile::encodeName(QString::fromStdString(fs::canonical(file).string())));
        qputenv("TIDYSTICK_BAD_FROM", QByteArray::number(static_cast<qulonglong>(from)));
        if (reader == Reader::all) {
            qputenv("LD_PRELOAD", TIDYSTICK_READ_ERROR);
        }
    }
    ~ReadError() {
        for (const char* const name : {"TIDYSTICK_BAD_FILE", "TIDYSTICK_BAD_FROM", "LD_PRELOAD"}) {
            qunsetenv(name);
        }
    }
    ReadError(const ReadError&) = delete;
    ReadError& operator=(const ReadError&) = delete;
    ReadError(ReadError&&) = delete;
    ReadError& operator=(ReadError&&) = delete;
};

// While it lives, ffmpeg is a shell script of these lines.
class FakeFfmpeg {
public:
    FakeFfmpeg(const QTemporaryDir& work, const std::string& lines) : m_path(qgetenv("PATH")) {
        const fs::path folder = work.filePath(u"fake"_s).toStdString();
        fs::create_directories(folder);
        std::ofstream(folder / "ffmpeg") << "#!/bin/sh\n" << lines;
        fs::permissions(folder / "ffmpeg", fs::perms::owner_all);
        qputenv("PATH", QByteArray::fromStdString(folder.string()) + ":" + m_path);
    }
    ~FakeFfmpeg() { qputenv("PATH", m_path); }
    FakeFfmpeg(const FakeFfmpeg&) = delete;
    FakeFfmpeg& operator=(const FakeFfmpeg&) = delete;
    FakeFfmpeg(FakeFfmpeg&&) = delete;
    FakeFfmpeg& operator=(FakeFfmpeg&&) = delete;

private:
    QByteArray m_path;
};

// A process that ended and waits for its parent to ask has no command line left.
bool runs(pid_t process) {
    std::ifstream file("/proc/" + std::to_string(process) + "/cmdline");
    return file.peek() != std::ifstream::traits_type::eof();
}

// The lines of a stand-in for ffmpeg that makes a copy of `bytes` at once, decoded to `samples`.
std::string copy_at_once(std::uintmax_t bytes, int samples) {
    return "for last; do :; done\n"
           "case $last in\n"
           "pipe:1) head -c " + std::to_string(samples) + " /dev/zero ;;\n"
           "*) truncate -s " + std::to_string(bytes) + " \"${last#file:}\" ;;\n"
           "esac\n";
}

// The lines of one that begins its copy, writes its process number to the file `told` and goes on for `seconds`.
std::string slow_copy(const fs::path& told, int seconds) {
    const std::string name = told.string();
    return "for last; do :; done\necho half > \"${last#file:}\"\necho $$ > '" + name + ".part'\nmv '" + name + ".part' '" + name +
           "'\nexec sleep " + std::to_string(seconds) + "\n";
}

pid_t number_in(const fs::path& file) {
    pid_t number = 0;
    std::ifstream(file) >> number;
    return number;
}

struct SongTag {
    const char* name; // TagLib's
    const char* ffmpeg_name;
    const char* value;
};

// The tags make_song writes besides the title: the others a conversion carries.
constexpr std::array<SongTag, 8> song_tags{{{"ARTIST", "artist", "Skupina"},
                                            {"ALBUM", "album", "Dážď"},
                                            {"ALBUMARTIST", "album_artist", "Zbor"},
                                            {"COMPOSER", "composer", "Skladateľ"},
                                            {"GENRE", "genre", "Folk"},
                                            {"DATE", "date", "1987"},
                                            {"TRACKNUMBER", "track", "7"},
                                            {"DISCNUMBER", "disc", "2"}}};

class AudioConversionTest : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        QVERIFY(m_work.isValid());
        qputenv("XDG_CACHE_HOME", QFile::encodeName(m_work.filePath(u"cache"_s)));
    }

    void a_rate_only_lowers() {
        const FormatSettings source_rate;
        FormatSettings to_48 = source_rate;
        to_48.sample_rate = dvd_rate;
        FormatSettings to_96 = source_rate;
        to_96.sample_rate = rate_96;
        // As the source, within what the format holds.
        QCOMPARE(converted_rate(AudioFormat::flac, source_rate, rate_96), rate_96);
        QCOMPARE(converted_rate(AudioFormat::flac, source_rate, rate_192), rate_192);
        // Never above the source.
        QCOMPARE(converted_rate(AudioFormat::flac, to_96, cd_rate), cd_rate);
        QCOMPARE(converted_rate(AudioFormat::flac, to_48, cd_rate), cd_rate);
        // Lowered to the setting, whatever its family.
        QCOMPARE(converted_rate(AudioFormat::flac, to_48, rate_88), dvd_rate);
        // A source whose rate could not be read keeps it: a setting never raises it.
        QCOMPARE(converted_rate(AudioFormat::flac, to_96, unknown_rate), as_source);
        // Above what the format holds: its highest of the source's family.
        QCOMPARE(converted_rate(AudioFormat::mp3, source_rate, rate_88), cd_rate);
        QCOMPARE(converted_rate(AudioFormat::mp3, source_rate, rate_96), dvd_rate);
        QCOMPARE(converted_rate(AudioFormat::mp3, source_rate, rate_176), cd_rate);
        QCOMPARE(converted_rate(AudioFormat::aac, source_rate, rate_176), rate_88);
        QCOMPARE(converted_rate(AudioFormat::aac, source_rate, rate_192), rate_96);
        // A rate MP3 cannot hold goes to the one below it.
        QCOMPARE(converted_rate(AudioFormat::mp3, source_rate, odd_rate), rate_32);
        // Not known: ffmpeg keeps it.
        QCOMPARE(converted_rate(AudioFormat::flac, source_rate, 0), as_source);
    }

    void a_depth_only_lowers() {
        const FormatSettings source_bits;
        FormatSettings to_16 = source_bits;
        to_16.bits = cd_bits;
        FormatSettings to_24 = source_bits;
        to_24.bits = studio_bits;
        QCOMPARE(converted_bits(source_bits, studio_bits), studio_bits);
        QCOMPARE(converted_bits(source_bits, cd_bits), cd_bits);
        QCOMPARE(converted_bits(to_24, cd_bits), cd_bits);
        QCOMPARE(converted_bits(to_16, studio_bits), cd_bits);
        // Above 24 bits players do not go; below 16 no target holds; a lossy source has none of its own.
        QCOMPARE(converted_bits(source_bits, float_bits), studio_bits);
        QCOMPARE(converted_bits(source_bits, low_bits), cd_bits);
        QCOMPARE(converted_bits(to_24, 0), cd_bits);
    }

    void the_formats_offer_their_rates() {
        QCOMPARE(offered_rates(AudioFormat::mp3).back(), dvd_rate);
        QCOMPARE(offered_rates(AudioFormat::aac).back(), rate_96);
        for (const AudioFormat target : {AudioFormat::ogg_vorbis, AudioFormat::flac, AudioFormat::wav, AudioFormat::alac}) {
            QCOMPARE(offered_rates(target).back(), rate_192);
        }
        QCOMPARE(conversion_ending(AudioFormat::aac), u".m4a"_s);
        QCOMPARE(conversion_ending(AudioFormat::alac), u".m4a"_s);
        QCOMPARE(conversion_ending(AudioFormat::ogg_vorbis), u".ogg"_s);
        QVERIFY(is_lossy(AudioFormat::opus));
        QVERIFY(!is_lossy(AudioFormat::flac));
    }

    void the_size_of_a_converted_song_is_estimated_by_its_length() {
        const AudioTags unknown{.format = AudioFormat::flac};
        QCOMPARE(estimated_size({AudioFormat::mp3, {}}, unknown, source_bytes), source_bytes);
        const AudioTags cd{.format = AudioFormat::flac, .length = std::chrono::seconds(song_seconds), .sample_rate = cd_rate,
                           .bits = cd_bits, .channels = stereo};
        QCOMPARE(estimated_size({AudioFormat::wav, {}}, cd, source_bytes), cd_second_bytes * song_seconds);
        for (const AudioFormat target : {AudioFormat::mp3, AudioFormat::aac}) {
            QCOMPARE(estimated_size({target, {}}, cd, source_bytes), second_bytes_at_256 * song_seconds);
            FormatSettings low = default_settings(target);
            low.kilobits = low_kilobits;
            QCOMPARE(estimated_size({target, low}, cd, source_bytes), second_bytes_at_128 * song_seconds);
        }
        FormatSettings variable = default_settings(AudioFormat::mp3);
        variable.variable = true;
        QCOMPARE(estimated_size({AudioFormat::mp3, variable}, cd, source_bytes), mp3_variable_second_bytes * song_seconds);
        QCOMPARE(estimated_size({AudioFormat::ogg_vorbis, default_settings(AudioFormat::ogg_vorbis)}, cd, source_bytes),
                 vorbis_second_bytes * song_seconds);
        for (const AudioFormat target : {AudioFormat::flac, AudioFormat::alac}) {
            const std::uintmax_t estimate = estimated_size({target, {}}, cd, source_bytes);
            QVERIFY(estimate < cd_second_bytes * song_seconds && estimate > cd_second_bytes * song_seconds / 2);
        }
        // Of a FLAC in an MP4 file the tags tell no depth, and the conversion asks ffprobe: the estimate takes the most. A lossy
        // song has none, nor has WavPack that is lossy.
        const auto of_no_depth = [&cd](AudioFormat format) {
            AudioTags tags = cd;
            tags.format = format;
            tags.bits = 0;
            return estimated_size({AudioFormat::wav, {}}, tags, source_bytes);
        };
        QCOMPARE(of_no_depth(AudioFormat::unknown), cd_second_bytes * song_seconds * studio_bits / cd_bits);
        QCOMPARE(of_no_depth(AudioFormat::mp3), cd_second_bytes * song_seconds);
        QCOMPARE(of_no_depth(AudioFormat::wavpack), cd_second_bytes * song_seconds);
    }

    void the_defaults_hold() {
        const ConversionSettings settings;
        QCOMPARE(settings.of(AudioFormat::mp3).kilobits, 256);
        QVERIFY(!settings.of(AudioFormat::mp3).variable);
        QCOMPARE(settings.of(AudioFormat::aac).kilobits, 256);
        QCOMPARE(settings.of(AudioFormat::ogg_vorbis).quality, 6);
        QCOMPARE(settings.of(AudioFormat::flac).compression, highest_flac_compression);
        for (const AudioFormat target : conversion_targets) {
            QCOMPARE(settings.of(target).sample_rate, as_source);
            QCOMPARE(settings.of(target).bits, as_source);
        }
    }

    void mp3_writes_id3v2_3_at_a_constant_or_variable_rate() {
        Conversion conversion;
        conversion.target = AudioFormat::mp3;
        const auto arguments = ffmpeg_arguments(conversion, {}, "/in", "/out");
        QVERIFY(std::ranges::search(arguments, std::array<std::string, 2>{"-b:a", "256k"}));
        QVERIFY(std::ranges::search(arguments, std::array<std::string, 2>{"-id3v2_version", "3"}));
        conversion.settings.variable = true;
        const auto variable = ffmpeg_arguments(conversion, {}, "/in", "/out");
        QVERIFY(std::ranges::search(variable, std::array<std::string, 2>{"-q:a", "0"}));
        // Paths are files, whatever they hold, and nothing but files is opened.
        QCOMPARE(variable.back(), "file:/out"s);
        QVERIFY(std::ranges::search(variable, std::array<std::string, 2>{"-protocol_whitelist", "file"}));
    }

    void without_ffmpeg_nothing_converts() {
        const QByteArray path = qgetenv("PATH");
        qputenv("PATH", QFile::encodeName(m_work.filePath(u"nothing-here"_s)));
        const bool found = can_convert();
        const Converted result = convert_song(TIDYSTICK_TESTS "/audio/song.flac", {}, out("none.mp3"), {});
        qputenv("PATH", path);
        QVERIFY(!found);
        QCOMPARE(result, Converted::failed);
        QVERIFY(!fs::exists(out("none.mp3")));
    }

    void every_file_to_every_format() {
        if (!tools_or_skip()) {
            return;
        }
        const QDir audio(QStringLiteral(TIDYSTICK_TESTS "/audio"));
        for (const QString& name : audio.entryList(QDir::Files)) {
            const fs::path source = QFile::encodeName(audio.filePath(name)).toStdString();
            const SourceSound sound = read_source_sound(source);
            const auto source_tags = read_audio_tags(source);
            const QString own_title = source_tags ? source_tags->title : QString();
            const std::chrono::milliseconds own_length = heard(source);
            for (const AudioFormat target : conversion_targets) {
                const fs::path made = out(name.toStdString() + "." + audio_format_name(target).toStdString() +
                                          conversion_ending(target).toStdString());
                const Converted result = convert_song(source, {target, default_settings(target)}, made, {});
                QVERIFY2(result == Converted::done, qPrintable(u"%1 to %2"_s.arg(name, audio_format_name(target))));
                const Probe read = probe(made);
                QCOMPARE(read.codec, codec_of(target, converted_bits({}, sound.bits)));
                // The format the window reads from it is the target.
                const auto made_tags = read_audio_tags(made);
                QCOMPARE(made_tags->format, target);
                QVERIFY2(lasts(made, own_length), qPrintable(u"%1 to %2"_s.arg(name, audio_format_name(target))));
                // The tags go along, but into WAV.
                if (target != AudioFormat::wav) {
                    QVERIFY2(read.title == own_title,
                             qPrintable(u"%1 to %2: %3"_s.arg(name, audio_format_name(target), read.title)));
                    QCOMPARE(made_tags->track, source_tags->track);
                    QCOMPARE(made_tags->disc, source_tags->disc);
                } else {
                    QVERIFY(read.title.isEmpty());
                }
            }
        }
    }

    void a_deep_song_keeps_its_rate_depth_tags_and_cover() {
        if (!tools_or_skip()) {
            return;
        }
        const fs::path deep = make_song("deep.flac", rate_96, studio_bits);
        for (const AudioFormat target : conversion_targets) {
            const fs::path made = out("deep-" + audio_format_name(target).toStdString() + conversion_ending(target).toStdString());
            QCOMPARE(convert_song(deep, {target, default_settings(target)}, made, {}), Converted::done);
            const Probe read = probe(made);
            QCOMPARE(read.rate, target == AudioFormat::mp3 ? dvd_rate : rate_96);
            if (is_lossless_target(target)) {
                QCOMPARE(read.bits, studio_bits);
            }
            QCOMPARE(has_picture(made), target != AudioFormat::wav);
            QCOMPARE(read.title.isEmpty(), target == AudioFormat::wav);
            const TagLib::FileRef reader(made.c_str(), false);
            const TagLib::PropertyMap tags = reader.properties();
            for (const auto& [key, ffmpeg_key, value] : song_tags) {
                QCOMPARE(tags.value(key).toString().to8Bit(true), target == AudioFormat::wav ? ""s : std::string(value));
            }
        }
        // Lowered by a setting.
        FormatSettings lower = default_settings(AudioFormat::flac);
        lower.bits = cd_bits;
        lower.sample_rate = cd_rate;
        const fs::path lowered = out("lowered.flac");
        QCOMPARE(convert_song(deep, {AudioFormat::flac, lower}, lowered, {}), Converted::done);
        QCOMPARE(probe(lowered).rate, cd_rate);
        QCOMPARE(probe(lowered).bits, cd_bits);
    }

    void a_setting_never_raises_rate_or_depth() {
        if (!tools_or_skip()) {
            return;
        }
        const fs::path cd = make_song("cd.flac", cd_rate, cd_bits);
        for (const AudioFormat target : {AudioFormat::flac, AudioFormat::wav, AudioFormat::alac}) {
            FormatSettings higher = default_settings(target);
            higher.bits = studio_bits;
            higher.sample_rate = rate_96;
            const fs::path made = out("cd-" + audio_format_name(target).toStdString() + conversion_ending(target).toStdString());
            QCOMPARE(convert_song(cd, {target, higher}, made, {}), Converted::done);
            QCOMPARE(probe(made).rate, cd_rate);
            QCOMPARE(probe(made).bits, cd_bits);
        }
    }

    void mp3_has_an_id3v2_3_tag_and_the_cover() {
        if (!tools_or_skip()) {
            return;
        }
        const fs::path made = out("tagged.mp3");
        QCOMPARE(convert_song(make_song("tagged.flac", cd_rate, cd_bits), {AudioFormat::mp3, {}}, made, {}), Converted::done);
        std::ifstream file(made, std::ios::binary);
        std::array<char, id3_header_bytes> header{};
        file.read(header.data(), header.size());
        QCOMPARE(std::string(header.data(), 3), "ID3"s);
        QCOMPARE(static_cast<int>(header.at(id3_version_byte)), id3v23);
        QVERIFY(has_picture(made));
    }

    // Neither the length nor the tags of a copy tell a silent one, or one of the wrong channels, from the song.
    void a_converted_copy_sounds_as_its_source() {
        if (!tools_or_skip()) {
            return;
        }
        for (const int bits : {cd_bits, studio_bits}) {
            const fs::path source = two_tones(bits);
            const QByteArray samples = samples_of(source);
            const std::array<double, stereo> levels = levels_of(samples);
            QVERIFY(levels.front() > levels.back() + 2 * level_tolerance_db);
            for (const AudioFormat target : conversion_targets) {
                const std::string name = std::to_string(bits) + "-" + audio_format_name(target).toStdString();
                const fs::path made = out("tones-" + name + conversion_ending(target).toStdString());
                QCOMPARE(convert_song(source, {target, default_settings(target)}, made, {}), Converted::done);
                const QByteArray copy = samples_of(made);
                if (is_lossless_target(target)) {
                    QVERIFY2(copy == samples, name.c_str());
                    continue;
                }
                const std::array<double, stereo> copied = levels_of(copy);
                for (std::size_t channel = 0; channel < copied.size(); ++channel) {
                    QVERIFY2(std::abs(copied.at(channel) - levels.at(channel)) <= level_tolerance_db,
                             qPrintable(u"%1: %2 dB for %3"_s.arg(QString::fromStdString(name)).arg(copied.at(channel)).arg(levels.at(channel))));
                }
            }
        }
    }

    void a_setting_sets_the_size_data() {
        QTest::addColumn<AudioFormat>("target");
        QTest::addColumn<FormatSettings>("small");
        QTest::addColumn<FormatSettings>("big");
        FormatSettings fastest = default_settings(AudioFormat::flac);
        fastest.compression = fastest_flac;
        QTest::newRow("FLAC's level") << AudioFormat::flac << default_settings(AudioFormat::flac) << fastest;
        FormatSettings low = default_settings(AudioFormat::mp3);
        low.kilobits = low_kilobits;
        QTest::newRow("MP3's bit rate") << AudioFormat::mp3 << low << default_settings(AudioFormat::mp3);
        FormatSettings best = default_settings(AudioFormat::mp3);
        best.variable = true;
        FormatSettings worst = best;
        worst.quality = lowest_mp3_quality;
        QTest::newRow("MP3's quality") << AudioFormat::mp3 << worst << best;
        low = default_settings(AudioFormat::aac);
        low.kilobits = low_kilobits;
        QTest::newRow("AAC's bit rate") << AudioFormat::aac << low << default_settings(AudioFormat::aac);
        low = default_settings(AudioFormat::ogg_vorbis);
        low.quality = low_vorbis_quality;
        QTest::newRow("Ogg Vorbis' quality") << AudioFormat::ogg_vorbis << low << default_settings(AudioFormat::ogg_vorbis);
    }

    void a_setting_sets_the_size() {
        if (!tools_or_skip()) {
            return;
        }
        QFETCH(const AudioFormat, target);
        QFETCH(const FormatSettings, small);
        QFETCH(const FormatSettings, big);
        const fs::path noise = m_work.filePath(u"noise.wav"_s).toStdString();
        QVERIFY(run(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-y"_s, u"-f"_s, u"lavfi"_s, u"-i"_s,
                                   u"anoisesrc=d=%1:c=pink:r=%2"_s.arg(noise_seconds).arg(cd_rate), u"-c:a"_s,
                                   u"pcm_s16le"_s, QString::fromStdString(noise.string())}));
        const std::string ending = conversion_ending(target).toStdString();
        fs::remove(out("small" + ending));
        fs::remove(out("big" + ending));
        QCOMPARE(convert_song(noise, {target, small}, out("small" + ending), {}), Converted::done);
        QCOMPARE(convert_song(noise, {target, big}, out("big" + ending), {}), Converted::done);
        QVERIFY(fs::file_size(out("small" + ending)) < fs::file_size(out("big" + ending)));
    }

    void the_converted_song_has_the_source_s_time_and_the_source_stays() {
        if (!tools_or_skip()) {
            return;
        }
        const fs::path source = make_song("timed.flac", cd_rate, cd_bits);
        const auto size = fs::file_size(source);
        const auto time = fs::last_write_time(source);
        QCOMPARE(convert_song(source, {AudioFormat::mp3, {}}, out("timed.mp3"), {}), Converted::done);
        QCOMPARE(fs::last_write_time(out("timed.mp3")), time);
        QCOMPARE(fs::file_size(source), size);
        QCOMPARE(fs::last_write_time(source), time);
    }

    // A playlist among the songs names an address: ffmpeg is not let to open it, though it would.
    void a_song_that_names_an_address_opens_nothing() {
        if (!tools_or_skip()) {
            return;
        }
        const LocalServer server;
        QVERIFY(server.port() > 0);
        // ffmpeg takes no list that is named as a song, whatever it is let to open.
        const fs::path playlist = m_work.filePath(u"list.m3u8"_s).toStdString();
        std::ofstream(playlist) << "#EXTM3U\n#EXT-X-TARGETDURATION:1\n#EXTINF:1,\nhttp://127.0.0.1:" << server.port()
                                << "/a.mp3\n#EXT-X-ENDLIST\n";
        const int unhindered = server.connections_during([&playlist] {
            static_cast<void>(run(u"ffmpeg"_s, {u"-nostdin"_s, u"-v"_s, u"quiet"_s, u"-protocol_whitelist"_s, u"file,http,tcp"_s, u"-i"_s,
                                                QString::fromStdString(playlist.string()), u"-f"_s, u"null"_s, u"-"_s}));
        });
        QVERIFY(unhindered > 0);
        Converted result = Converted::done;
        const int connections = server.connections_during([&] {
            result = convert_song(playlist, {AudioFormat::flac, {}}, out("list.flac"), {});
        });
        QCOMPARE(connections, 0);
        QCOMPARE(result, Converted::failed);
        QVERIFY(!fs::exists(out("list.flac")));
    }

    // A list of files of the concat format dressed as a song would read the songs it names: only songs are opened.
    void a_song_that_lists_other_files_opens_none() {
        if (!tools_or_skip()) {
            return;
        }
        QVERIFY(QFile::copy(TIDYSTICK_TESTS "/audio/song.flac", m_work.filePath(u"near.flac"_s)));
        const fs::path list = m_work.filePath(u"concat.mp3"_s).toStdString();
        std::ofstream(list) << "ffconcat version 1.0\nfile near.flac\n";
        QCOMPARE(convert_song(list, {AudioFormat::flac, {}}, out("concat.flac"), {}), Converted::failed);
        QVERIFY(!fs::exists(out("concat.flac")));
    }

    // A picture beyond what is read of a source's tags is left out, and the song converted without it.
    void a_huge_picture_is_left_out() {
        if (!tools_or_skip()) {
            return;
        }
        const fs::path source = huge_picture_mp3();
        // Into MP3, whose tag could hold it.
        const fs::path made = out("huge.mp3");
        QCOMPARE(convert_song(source, {AudioFormat::mp3, {}}, made, {}), Converted::done);
        QVERIFY(!has_picture(made));
    }

    void what_is_no_song_fails_and_leaves_nothing() {
        if (!tools_or_skip()) {
            return;
        }
        const fs::path junk = m_work.filePath(u"junk.flac"_s).toStdString();
        std::ofstream(junk) << "no song";
        QCOMPARE(convert_song(junk, {AudioFormat::mp3, {}}, out("junk.mp3"), {}), Converted::failed);
        QVERIFY(!fs::exists(out("junk.mp3")));
    }

    // Songs that play from end to end, but state no length, a wrong one, or only that of a part.
    void a_sound_song_of_a_doubtful_length_is_converted_whole_data() {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<std::chrono::milliseconds>("length");
        QTest::newRow("AAC stream") << u"stream.aac"_s << tone_length;
        QTest::newRow("AAC stream in LATM") << u"latm.aac"_s << tone_length;
        QTest::newRow("Wave64") << u"w64.wav"_s << tone_length;
        QTest::newRow("RF64") << u"rf64.wav"_s << tone_length;
        QTest::newRow("WAV written to a pipe") << u"pipe.wav"_s << tone_length;
        QTest::newRow("FLAC written to a pipe") << u"pipe.flac"_s << tone_length;
        QTest::newRow("MP3 at a variable rate, without a Xing header") << u"variable.mp3"_s << tone_length;
        QTest::newRow("two MP3 files joined") << u"joined.mp3"_s << 2 * tone_length;
        QTest::newRow("MP3 with zeros behind its last frame") << u"padded.mp3"_s << tone_length;
        QTest::newRow("MP3 with zeros between its tag and its first frame") << u"gap.mp3"_s << tone_length;
        QTest::newRow("MP3 with zeros at its start, without a tag") << u"late.mp3"_s << tone_length;
        QTest::newRow("M4A whose second half an editor cut off without encoding anew") << u"trimmed.m4a"_s << tone_length / 2;
        QTest::newRow("two Ogg files joined") << u"joined.ogg"_s << 2 * tone_length;
        QTest::newRow("FLAC in an Ogg file") << u"song.oga"_s << tone_length;
    }

    void a_sound_song_of_a_doubtful_length_is_converted_whole() {
        if (!tools_or_skip()) {
            return;
        }
        QFETCH(const QString, kind);
        QFETCH(const std::chrono::milliseconds, length);
        const fs::path source = doubtful_song(kind);
        for (const AudioFormat target : {AudioFormat::mp3, AudioFormat::flac}) {
            const fs::path made = out("whole" + conversion_ending(target).toStdString());
            fs::remove(made);
            if (!decodes(kind)) {
                QCOMPARE(convert_song(source, {target, default_settings(target)}, made, {}), Converted::failed);
                QVERIFY(!fs::exists(made));
                continue;
            }
            QCOMPARE(convert_song(source, {target, default_settings(target)}, made, {}), Converted::done);
            QVERIFY2(lasts(made, length), qPrintable(QString::number(heard(made).count())));
        }
    }

    // The pages of an Ogg file each tell a time and hold a checksum: songs joined, cut out of a running stream or cut short.
    void a_sound_ogg_of_a_doubtful_length_is_converted_whole_data() {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<QByteArray>("file");
        if (!has_tools()) {
            QTest::newRow("no ffmpeg") << QString() << QByteArray();
            return;
        }
        for (const QString& ending : {u"ogg"_s, u"opus"_s}) {
            const QByteArray song = noise_in_ogg(ending, long_part_seconds);
            const auto row = [&ending](const char* name, const QByteArray& file) {
                QTest::newRow(qPrintable(u"%1, %2"_s.arg(QLatin1StringView(name), ending))) << ending << file;
            };
            row("two different songs joined", noise_in_ogg(ending, short_part_seconds) + song);
            // A program that saves a running stream keeps its clock.
            row("its clock starts late", noise_in_ogg(ending, long_part_seconds, {u"-ss"_s, QString::number(late_start_seconds), u"-copyts"_s}));
            row("cut short", song.chopped(song.size() / 4));
        }
    }

    void a_sound_ogg_of_a_doubtful_length_is_converted_whole() {
        if (!tools_or_skip()) {
            return;
        }
        QFETCH(const QString, kind);
        QFETCH(const QByteArray, file);
        const fs::path source = saved(u"doubtful."_s + kind, file);
        const std::chrono::milliseconds length = heard(source);
        QVERIFY(length > std::chrono::seconds(short_part_seconds));
        for (const AudioFormat target : {AudioFormat::mp3, AudioFormat::flac}) {
            const fs::path made = out("doubtful" + conversion_ending(target).toStdString());
            fs::remove(made);
            QCOMPARE(convert_song(source, {target, default_settings(target)}, made, {}), Converted::done);
            QVERIFY2(lasts(made, length), qPrintable(QString::number(heard(made).count())));
        }
    }

    // All songs last as long, so what is left when one is lost is as long as the time the file states.
    void an_ogg_that_loses_one_of_its_songs_fails_data() {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<QByteArray>("file");
        QTest::addColumn<int>("songs");
        if (!has_tools()) {
            QTest::newRow("no ffmpeg") << QString() << QByteArray() << 0;
            return;
        }
        constexpr int two = 2;
        constexpr int three = 3;
        const QByteArray opus = noise_in_ogg(u"opus"_s, short_part_seconds);
        const QByteArray other = noise_in_ogg(u"opus"_s, short_part_seconds, {}, 1);
        QTest::newRow("Opus with one channel, then with two") << u"opus"_s << other + opus << two;
        QByteArray damaged = noise_in_ogg(u"ogg"_s, short_part_seconds) + noise_in_ogg(u"ogg"_s, short_part_seconds);
        const qsizetype half = damaged.size() / 2;
        const qsizetype fifth = damaged.size() / 5;
        QTest::newRow("Vorbis, a fifth overwritten from the middle on")
            << u"ogg"_s << damaged.replace(half, fifth, QByteArray(fifth, damage_byte)) << two;
        QTest::newRow("Opus, the second song overwritten") << u"opus"_s << opus + QByteArray(opus.size(), damage_byte) << two;
        // Of the second one only its first page is left, which a first page follows.
        const qsizetype second_page = other.indexOf("OggS", 1);
        QTest::newRow("Opus, the second of three songs overwritten behind its first page")
            << u"opus"_s << opus + other.first(second_page) + QByteArray(other.size() - second_page, damage_byte) + opus << three;
    }

    void an_ogg_that_loses_one_of_its_songs_fails() {
        if (!tools_or_skip()) {
            return;
        }
        QFETCH(const QString, kind);
        QFETCH(const QByteArray, file);
        QFETCH(const int, songs);
        const fs::path source = saved(u"loses."_s + kind, file);
        // Another ffmpeg may read both songs where the channels change.
        const std::chrono::seconds all(songs * short_part_seconds);
        const bool reads_all = lasts(source, all);
        // Whatever ffmpeg makes of it, the lost one counts.
        const std::optional<std::chrono::milliseconds> length = read_sound_length(source);
        // What is damaged is counted by its bytes, so not to the second.
        QVERIFY(length && *length > all - std::chrono::seconds(short_part_seconds) / 2);
        for (const AudioFormat target : {AudioFormat::mp3, AudioFormat::flac}) {
            const fs::path made = out("loses" + conversion_ending(target).toStdString());
            fs::remove(made);
            QCOMPARE(convert_song(source, {target, default_settings(target)}, made, {}), reads_all ? Converted::done : Converted::failed);
            QCOMPARE(fs::exists(made), reads_all);
            QVERIFY(!reads_all || lasts(made, all));
        }
    }

    // WAV holds its sizes in 32 bits. A stand-in for ffmpeg makes such a file at once, without its bytes.
    void a_wav_of_4_gib_fails() {
        if (!tools_or_skip()) {
            return;
        }
        const fs::path song = TIDYSTICK_TESTS "/audio/cbr.mp3";
        for (const auto& [bytes, result] : {std::pair(most_wav_bytes, Converted::done), std::pair(most_wav_bytes + 1, Converted::failed)}) {
            const FakeFfmpeg fake(m_work, copy_at_once(bytes, heard_samples_of_cbr));
            const fs::path made = out("big.wav");
            QCOMPARE(convert_song(song, {AudioFormat::wav, {}}, made, {}), result);
            QCOMPARE(fs::exists(made), result == Converted::done);
            fs::remove(made);
        }
    }

    void a_copy_short_by_half_a_second_fails() {
        const fs::path song = TIDYSTICK_TESTS "/audio/cbr.mp3";
        for (const auto& [samples, result] : {std::pair(heard_samples_of_cbr, Converted::done),
                                              std::pair(heard_samples_of_cbr - missing_samples, Converted::failed)}) {
            const FakeFfmpeg fake(m_work, copy_at_once(source_bytes, samples));
            const fs::path made = out("short.wav");
            QCOMPARE(convert_song(song, {AudioFormat::wav, {}}, made, {}), result);
            QCOMPARE(fs::exists(made), result == Converted::done);
            fs::remove(made);
        }
    }

    // ffmpeg would hold the song open on the stick and write on.
    void ffmpeg_ends_when_the_program_is_killed() {
        const fs::path told = m_work.filePath(u"ffmpeg-id"_s).toStdString();
        const FakeFfmpeg fake(m_work, slow_copy(told, long_sleep_seconds));
        const fs::path made = out("killed.mp3");
        const pid_t program = fork();
        if (program == 0) {
            static_cast<void>(convert_song(TIDYSTICK_TESTS "/audio/cbr.mp3", {AudioFormat::mp3, {}}, made, {}));
            _exit(1);
        }
        QVERIFY(program > 0);
        const bool started = QTest::qWaitFor([&told] { return fs::exists(told); }, process_timeout_ms);
        kill(program, SIGKILL);
        waitpid(program, nullptr, 0);
        QVERIFY(started);
        const pid_t ffmpeg = number_in(told);
        QVERIFY(ffmpeg > 0);
        const bool ended = QTest::qWaitFor([ffmpeg] { return !runs(ffmpeg); }, end_timeout_ms);
        if (!ended) {
            kill(ffmpeg, SIGKILL);
        }
        QVERIFY(ended);
    }

    // Linux ends a program that writes beyond the user's limit, unless it asks to be told.
    void a_file_size_limit_is_survived() {
        const fs::path file = out("limited");
        const pid_t program = fork();
        if (program == 0) {
            static_cast<void>(std::signal(SIGXFSZ, SIG_DFL));
            survive_a_file_size_limit();
            const rlimit limit{.rlim_cur = last_bytes, .rlim_max = last_bytes};
            setrlimit(RLIMIT_FSIZE, &limit);
            const std::string bytes(padding_bytes, damage_byte);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open is one
            const int output = open(file.c_str(), O_WRONLY | O_CREAT, S_IRUSR | S_IWUSR);
            // Up to the limit, then not at all.
            const bool partly = write(output, bytes.data(), bytes.size()) == static_cast<ssize_t>(last_bytes);
            _exit(partly && write(output, bytes.data(), bytes.size()) < 0 && errno == EFBIG ? 0 : 1);
        }
        int status = 0;
        QCOMPARE(waitpid(program, &status, 0), program);
        QVERIFY(WIFEXITED(status));
        QCOMPARE(WEXITSTATUS(status), 0);
    }

    // Newer ffmpegs end at the second song, older ones read both.
    void joined_songs_of_two_rates_are_converted_whole_or_not_at_all() {
        if (!tools_or_skip()) {
            return;
        }
        std::ostringstream songs;
        for (const int rate : {cd_rate, dvd_rate}) {
            const QString song = m_work.filePath(u"rate-%1.ogg"_s.arg(rate));
            QVERIFY(run(u"ffmpeg"_s, {u"-nostdin"_s, u"-v"_s, u"error"_s, u"-i"_s, QStringLiteral(TIDYSTICK_TESTS "/audio/tone.flac"),
                                      u"-ar"_s, QString::number(rate), u"-c:a"_s, u"libvorbis"_s, song}));
            songs << std::ifstream(song.toStdString(), std::ios::binary).rdbuf();
        }
        const fs::path source = m_work.filePath(u"two-rates.ogg"_s).toStdString();
        std::ofstream(source, std::ios::binary) << songs.str();
        const bool reads_both = lasts(source, 2 * tone_length);
        const fs::path made = out("two-rates.flac");
        QCOMPARE(convert_song(source, {AudioFormat::flac, {}}, made, {}), reads_both ? Converted::done : Converted::failed);
        QCOMPARE(fs::exists(made), reads_both);
        QVERIFY(!reads_both || lasts(made, 2 * tone_length));
    }

    // ffmpeg opens each of these, passes over the damage and ends with success.
    void a_damaged_song_that_still_opens_fails_data() {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<bool>("only_the_start_left");
        for (const char* const kind : {"song.flac", "song.mp3", "song.ogg", "song.m4a", "stream.aac", "latm.aac", "variable.mp3",
                                       "pipe.flac", "joined.mp3", "joined.ogg", "song.oga", "gap.mp3", "late.mp3"}) {
            QTest::newRow(qPrintable(u"%1, second quarter overwritten"_s.arg(QLatin1StringView(kind)))) << QString::fromLatin1(kind) << false;
        }
        for (const char* const kind : {"song.flac", "song.mp3", "stream.aac"}) {
            QTest::newRow(qPrintable(u"%1, zeros behind its start"_s.arg(QLatin1StringView(kind)))) << QString::fromLatin1(kind) << true;
        }
    }

    void a_damaged_song_that_still_opens_fails() {
        if (!tools_or_skip()) {
            return;
        }
        QFETCH(const QString, kind);
        QFETCH(const bool, only_the_start_left);
        const fs::path sound = doubtful_song(kind);
        QFile file(QString::fromStdString(sound.string()));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QByteArray bytes = file.readAll();
        const qsizetype quarter = bytes.size() / 4;
        if (only_the_start_left) {
            bytes.replace(quarter, bytes.size() - quarter, QByteArray(bytes.size() - quarter, '\0'));
        } else {
            bytes.replace(quarter, quarter, QByteArray(quarter, damage_byte));
        }
        const fs::path damaged = m_work.filePath(u"damaged-"_s + kind).toStdString();
        std::ofstream(damaged, std::ios::binary) << bytes.toStdString();
        QVERIFY(!decodes(kind) || heard(damaged) < heard(sound) - copy_tolerance);
        for (const AudioFormat target : {AudioFormat::mp3, AudioFormat::flac}) {
            const fs::path made = out("damaged" + conversion_ending(target).toStdString());
            QCOMPARE(convert_song(damaged, {target, default_settings(target)}, made, {}), Converted::failed);
            QVERIFY(!fs::exists(made));
        }
    }

    // ffmpeg ends with success then too, with the sound up to there. At the song's end the length does not tell it.
    void a_read_error_fails_data() {
        QTest::addColumn<QString>("kind");
        for (const char* const kind : {"song.flac", "song.mp3", "song.ogg", "song.m4a", "song.wav", "stream.aac", "w64.wav",
                                       "rf64.wav"}) {
            QTest::newRow(kind) << QString::fromLatin1(kind);
        }
    }

    void a_read_error_fails() {
        if (!tools_or_skip()) {
            return;
        }
        QFETCH(const QString, kind);
        const fs::path source = doubtful_song(kind);
        const std::uintmax_t size = fs::file_size(source);
        const fs::path made = out("unread.flac");
        for (const std::uintmax_t from : {size / 2, size - last_bytes}) {
            const ReadError error(source, from);
            QCOMPARE(convert_song(source, {AudioFormat::flac, {}}, made, {}), Converted::failed);
            QVERIFY(!fs::exists(made));
        }
        QCOMPARE(convert_song(source, {AudioFormat::flac, {}}, made, {}), Converted::done);
        fs::remove(made);
    }

    // The program's own reading of a song, for its length, cover and tags, can meet a bad place too, as in a tag behind the
    // sound. What lies there nobody can read: the song is converted whole, without it.
    void a_read_error_of_the_program_alone_costs_no_sound_data() {
        QTest::addColumn<QString>("kind");
        for (const char* const kind : {"song.mp3", "song.flac", "song.ogg", "song.m4a", "song.wv"}) {
            QTest::newRow(kind) << QString::fromLatin1(kind);
        }
    }

    void a_read_error_of_the_program_alone_costs_no_sound() {
        if (!tools_or_skip()) {
            return;
        }
        QFETCH(const QString, kind);
        const fs::path source = m_work.filePath(u"covered-"_s + kind).toStdString();
        fs::copy_file(doubtful_song(kind), source);
        const std::uintmax_t bare = fs::file_size(source);
        QCOMPARE(copy_pictures(covered_tone(), source), Copied::copied);
        QVERIFY(has_picture(source));
        // Inside the cover, which these keep behind the sound and the others before it.
        const bool at_the_end = kind == u"song.wv"_s || kind == u"song.m4a"_s;
        const std::uintmax_t from = at_the_end ? bare + last_bytes : fs::file_size(noisy_cover()) / 2;
        const fs::path made = out("unread-" + kind.toStdString() + ".flac");
        const ReadError error(source, from, Reader::program_alone);
        QCOMPARE(convert_song(source, {AudioFormat::flac, {}}, made, {}), Converted::done);
        QVERIFY(lasts(made, tone_length));
        QVERIFY(!has_picture(made));
    }

    // The disk of the converted copies runs full while ffmpeg writes the sound, or while the cover is put in, which TagLib
    // does not tell: the copy then lacks the end of its sound or of its tag. The song is not at fault.
    void a_full_disk_fails_data() {
        QTest::addColumn<AudioFormat>("target");
        for (const AudioFormat target : conversion_targets) {
            QTest::newRow(qPrintable(audio_format_name(target))) << target;
        }
    }

    void a_full_disk_fails() {
        if (!tools_or_skip()) {
            return;
        }
        QFETCH(const AudioFormat, target);
        const fs::path source = covered_tone();
        const Conversion conversion{target, default_settings(target)};
        // ffmpeg leaves a file that is there as it is: AAC and ALAC share an ending.
        const fs::path made = out("full-" + audio_format_name(target).toStdString() + conversion_ending(target).toStdString());
        QVERIFY(!fs::exists(made));
        QCOMPARE(convert_song(source, conversion, made, {}), Converted::done);
        QVERIFY(lasts(made, tone_length));
        QCOMPARE(has_picture(made), target != AudioFormat::wav);
        const std::uintmax_t size = fs::file_size(made);
        const std::uintmax_t cover = target == AudioFormat::wav ? 0 : fs::file_size(noisy_cover());
        fs::remove(made);
        std::vector<std::uintmax_t> limits{(size - cover) / 2};
        if (cover > 0) {
            // All but a sliver of the cover fits, half of it, only a sliver. Of an MP3 the sliver missing is more than its
            // last frame, which holds no sound.
            const std::uintmax_t sliver = cover / 100;
            limits.insert(limits.end(), {size - sliver, size - (cover / 2), size - cover + sliver});
        }
        for (const std::uintmax_t limit : limits) {
            const Converted result = [&] {
                const FileSizeLimit full(limit);
                return convert_song(source, conversion, made, {});
            }();
            QVERIFY2(result == Converted::computer_full, qPrintable(u"%1 of %2 bytes"_s.arg(limit).arg(size)));
            QVERIFY(!fs::exists(made));
        }
        const FileSizeLimit enough(size);
        QCOMPARE(convert_song(source, conversion, made, {}), Converted::done);
    }

    // A damaged song stays one while the disk has room.
    void a_folder_that_cannot_be_written_is_the_computer_s_fault() {
        if (!tools_or_skip()) {
            return;
        }
        const fs::path source = TIDYSTICK_TESTS "/audio/song.flac";
        QCOMPARE(convert_song(source, {AudioFormat::mp3, {}}, m_work.filePath(u"gone/a.mp3"_s).toStdString(), {}),
                 Converted::computer_folder);
        const fs::path locked = m_work.filePath(u"locked"_s).toStdString();
        fs::create_directories(locked);
        fs::permissions(locked, read_only_folder);
        QCOMPARE(convert_song(source, {AudioFormat::mp3, {}}, locked / "a.mp3", {}), Converted::computer_folder);
        fs::permissions(locked, fs::perms::owner_all);
        QCOMPARE(error_of_the_computer(Converted::computer_folder), (Error{ErrorKind::computer_folder, conversion_cache().string()}));
        QCOMPARE(error_of_the_computer(Converted::computer_full).kind, ErrorKind::computer_full);
    }

    void a_cache_that_cannot_be_made_names_the_computer_s_folder() {
        const QByteArray cache = qgetenv("XDG_CACHE_HOME");
        const fs::path locked = m_work.filePath(u"locked-cache"_s).toStdString();
        fs::create_directories(locked);
        fs::permissions(locked, read_only_folder);
        qputenv("XDG_CACHE_HOME", QByteArray::fromStdString(locked.string()));
        Error told;
        try {
            const ConversionFolder folder;
        } catch (const Refusal& refusal) {
            told = refusal.error();
        }
        qputenv("XDG_CACHE_HOME", cache);
        fs::permissions(locked, fs::perms::owner_all);
        QCOMPARE(told, (Error{ErrorKind::computer_folder, (locked / "tidystick").string()}));
    }

    // ffmpeg reads no APE tag behind an MP3, and no tag beside an ID3v2 one: what the list shows arrives all the same, and
    // what ffmpeg carried stays.
    void tags_ffmpeg_does_not_read_go_along() {
        if (!tools_or_skip()) {
            return;
        }
        const fs::path source = ape_tagged_mp3(false);
        const fs::path both = ape_tagged_mp3(true);
        QCOMPARE(read_audio_tags(source)->title, title);
        for (const AudioFormat target : conversion_targets) {
            const std::string name = audio_format_name(target).toStdString() + conversion_ending(target).toStdString();
            const fs::path made = out("ape-" + name);
            QCOMPARE(convert_song(source, {target, default_settings(target)}, made, {}), Converted::done);
            const TagLib::PropertyMap tags = TagLib::FileRef(made.c_str(), false).properties();
            const bool takes_tags = target != AudioFormat::wav;
            QCOMPARE(read_audio_tags(made)->title, takes_tags ? title : QString());
            for (const auto& [key, ffmpeg_key, value] : song_tags) {
                QCOMPARE(tags.value(key).toString().to8Bit(true), takes_tags ? std::string(value) : ""s);
            }
            // About the source's own encoding, and wrong for the copy.
            QVERIFY(tags.value("ENCODER_DELAY").isEmpty());
            if (takes_tags) {
                const fs::path of_both = out("both-" + name);
                QCOMPARE(convert_song(both, {target, default_settings(target)}, of_both, {}), Converted::done);
                const TagLib::PropertyMap mixed = TagLib::FileRef(of_both.c_str(), false).properties();
                QCOMPARE(mixed.value("TITLE").toString().to8Bit(true), "ID3"s);
                QCOMPARE(mixed.value("ARTIST").toString().to8Bit(true), "Skupina"s);
            }
        }
    }

    // An ID3v2 genre that is a number stands for one of ID3v1's list, and TagLib reads none of another number: the song goes
    // without it.
    void a_genre_no_mp3_can_hold_costs_no_song() {
        if (!tools_or_skip()) {
            return;
        }
        const fs::path source = make_song("genre.flac", cd_rate, cd_bits);
        {
            TagLib::FileRef file(source.c_str(), false);
            TagLib::PropertyMap tags = file.properties();
            tags.replace("GENRE", TagLib::String("1980"));
            file.setProperties(tags);
            QVERIFY(file.save());
        }
        const fs::path made = out("genre.mp3");
        QCOMPARE(convert_song(source, {AudioFormat::mp3, {}}, made, {}), Converted::done);
        QCOMPARE(read_audio_tags(made)->title, title);
    }

    void a_depth_is_kept_data() {
        QTest::addColumn<QStringList>("encoding");
        QTest::addColumn<QString>("name");
        QTest::addColumn<int>("bits");
        QTest::newRow("ALAC, 24 bits") << QStringList{u"-c:a"_s, u"alac"_s, u"-sample_fmt"_s, u"s32p"_s} << u"24.alac.m4a"_s << studio_bits;
        QTest::newRow("AIFF, 24 bits") << QStringList{u"-c:a"_s, u"pcm_s24be"_s} << u"24.aiff"_s << studio_bits;
        QTest::newRow("WavPack, 24 bits") << QStringList{u"-c:a"_s, u"wavpack"_s, u"-sample_fmt"_s, u"s32p"_s} << u"24.wv"_s << studio_bits;
        // TagLib tells no depth of these.
        const QStringList deep{u"-c:a"_s, u"pcm_s24le"_s};
        QTest::newRow("Wave64, 24 bits") << deep + QStringList{u"-f"_s, u"w64"_s} << u"24.w64.wav"_s << studio_bits;
        QTest::newRow("RF64, 24 bits") << deep + QStringList{u"-rf64"_s, u"always"_s} << u"24.rf64.wav"_s << studio_bits;
        QTest::newRow("FLAC in an MP4 file, 24 bits")
            << QStringList{u"-c:a"_s, u"copy"_s, u"-f"_s, u"mp4"_s} << u"24.m4a"_s << studio_bits;
        QTest::newRow("Wave64, 16 bits")
            << QStringList{u"-c:a"_s, u"pcm_s16le"_s, u"-f"_s, u"w64"_s} << u"16.w64.wav"_s << cd_bits;
        QTest::newRow("AAC in LATM, which has none") << QStringList{u"-c:a"_s, u"aac"_s, u"-f"_s, u"latm"_s} << u"latm.aac"_s << cd_bits;
    }

    void a_depth_is_kept() {
        if (!tools_or_skip()) {
            return;
        }
        QFETCH(const QStringList, encoding);
        QFETCH(const QString, name);
        QFETCH(const int, bits);
        const QString source = m_work.filePath(u"depth-"_s + name);
        // The tone is 24 bits deep.
        QVERIFY(run(u"ffmpeg"_s, QStringList{u"-v"_s, u"error"_s, u"-i"_s, QStringLiteral(TIDYSTICK_TESTS "/audio/tone.flac")} +
                                     encoding + QStringList{source}));
        const fs::path made = out("depth.flac");
        fs::remove(made);
        if (!decodes(name)) {
            QCOMPARE(convert_song(source.toStdString(), {AudioFormat::flac, {}}, made, {}), Converted::failed);
            QVERIFY(!fs::exists(made));
            return;
        }
        QCOMPARE(convert_song(source.toStdString(), {AudioFormat::flac, {}}, made, {}), Converted::done);
        QCOMPARE(probe(made).bits, bits);
    }

    void a_depth_nothing_tells_counts_as_24_bits() {
        const fs::path junk = m_work.filePath(u"untold.wav"_s).toStdString();
        std::ofstream(junk) << "no song";
        QCOMPARE(read_source_sound(junk).bits, studio_bits);
    }

    // ALAC holds one layout of each number of channels, and ffmpeg mixes another one down without a word.
    void a_lossless_copy_keeps_every_channel_or_fails_data() {
        QTest::addColumn<int>("channels");
        QTest::addColumn<AudioFormat>("target");
        QTest::addColumn<Converted>("result");
        QTest::newRow("3 to ALAC") << three_channels << AudioFormat::alac << Converted::failed;
        QTest::newRow("8 to ALAC") << most_flac_channels << AudioFormat::alac << Converted::failed;
        QTest::newRow("6 to ALAC") << surround << AudioFormat::alac << Converted::done;
        QTest::newRow("3 to FLAC") << three_channels << AudioFormat::flac << Converted::done;
        QTest::newRow("8 to WAV") << most_flac_channels << AudioFormat::wav << Converted::done;
        // It holds two, as every MP3.
        QTest::newRow("6 to MP3") << surround << AudioFormat::mp3 << Converted::done;
    }

    void a_lossless_copy_keeps_every_channel_or_fails() {
        if (!tools_or_skip()) {
            return;
        }
        QFETCH(const int, channels);
        QFETCH(const AudioFormat, target);
        QFETCH(const Converted, result);
        const QString source = m_work.filePath(u"channels-%1.wav"_s.arg(channels));
        QVERIFY(run(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-y"_s, u"-f"_s, u"lavfi"_s, u"-i"_s,
                                  u"sine=r=%1:d=%2"_s.arg(cd_rate).arg(song_seconds), u"-ac"_s, QString::number(channels),
                                  u"-c:a"_s, u"pcm_s24le"_s, source}));
        const fs::path made = out("channels" + conversion_ending(target).toStdString());
        fs::remove(made);
        QCOMPARE(convert_song(source.toStdString(), {target, default_settings(target)}, made, {}), result);
        QCOMPARE(fs::exists(made), result == Converted::done);
        if (result == Converted::done && is_lossless_target(target)) {
            QCOMPARE(read_audio_tags(made)->channels, channels);
        }
    }

    void a_stop_leaves_nothing() {
        if (!tools_or_skip()) {
            return;
        }
        const std::stop_source stop;
        stop.request_stop();
        const std::stop_token stopped = stop.get_token();
        QCOMPARE(convert_song(TIDYSTICK_TESTS "/audio/song.flac", {AudioFormat::mp3, {}}, out("stopped.mp3"), stopped),
                 Converted::stopped);
        QVERIFY(!fs::exists(out("stopped.mp3")));
    }

    // Half of a long song may be converted then.
    void a_stop_ends_a_running_ffmpeg() {
        const fs::path told = m_work.filePath(u"stopped-id"_s).toStdString();
        const FakeFfmpeg fake(m_work, slow_copy(told, short_sleep_seconds));
        const fs::path made = out("half.mp3");
        const std::stop_source stop;
        std::chrono::steady_clock::time_point asked;
        std::jthread asker([&](const std::stop_token& ended) {
            while (!fs::exists(told) && !ended.stop_requested()) {
                std::this_thread::sleep_for(look_step);
            }
            asked = std::chrono::steady_clock::now();
            stop.request_stop();
        });
        const Converted result = convert_song(TIDYSTICK_TESTS "/audio/cbr.mp3", {AudioFormat::mp3, {}}, made, stop.get_token());
        const auto ended = std::chrono::steady_clock::now();
        asker.request_stop();
        asker.join();
        QCOMPARE(result, Converted::stopped);
        QVERIFY(ended - asked < std::chrono::milliseconds(end_timeout_ms));
        QVERIFY(!fs::exists(made));
        const pid_t ffmpeg = number_in(told);
        QVERIFY(ffmpeg > 0);
        QVERIFY(!runs(ffmpeg));
    }

    // Of a second window, which would lose its copies, or of another user's.
    void the_folder_of_a_run_that_goes_on_stays() {
        const fs::path cache = conversion_cache();
        std::vector<fs::path> others;
        for (const pid_t owner : {getpid(), first_process}) {
            others.push_back(cache / ("write-" + std::to_string(owner) + "-x"));
            fs::create_directories(others.back());
            std::ofstream(others.back() / "0.mp3") << "converted";
        }
        {
            const ConversionFolder folder;
        }
        for (const fs::path& other : others) {
            QVERIFY(fs::exists(other / "0.mp3"));
        }
        fs::remove_all(cache);
    }

    void a_write_s_folder_goes_with_it_and_takes_what_a_killed_run_left() {
        const fs::path cache = conversion_cache();
        QCOMPARE(cache, fs::path(m_work.filePath(u"cache/tidystick"_s).toStdString()));
        fs::create_directories(cache);
        const fs::path left = cache / killed_run_folder;
        fs::create_directories(left);
        std::ofstream(left / "0.mp3") << "half";
        fs::path made;
        {
            const ConversionFolder folder;
            made = folder.path();
            QVERIFY(fs::is_directory(made));
            QVERIFY(!fs::exists(left));
            QCOMPARE(fs::status(cache).permissions() & fs::perms::all, fs::perms::owner_all);
            std::ofstream(made / "0.mp3") << "converted";
        }
        QVERIFY(!fs::exists(made));
        QVERIFY(!fs::exists(cache));
    }

private:
    // tone.flac in another format or container, by its name here, made once.
    fs::path encoded_tone(const QString& kind) {
        const QString made = m_work.filePath(u"tone-"_s + kind);
        if (QFile::exists(made)) {
            return made.toStdString();
        }
        const auto encode = [&made](const QStringList& arguments, const QString& output) {
            QByteArray piped;
            QVERIFY(run(u"ffmpeg"_s, QStringList{u"-nostdin"_s, u"-v"_s, u"error"_s, u"-i"_s,
                                                 QStringLiteral(TIDYSTICK_TESTS "/audio/tone.flac")} +
                                         arguments + QStringList{output},
                        &piped));
            if (output == u"pipe:1"_s) {
                std::ofstream(made.toStdString(), std::ios::binary) << piped.toStdString();
            }
        };
        const std::array<std::pair<QString, QStringList>, 12> in_a_file{{
            {u"song.flac"_s, {u"-c:a"_s, u"copy"_s}},
            {u"song.mp3"_s, {u"-b:a"_s, u"192k"_s}},
            {u"song.ogg"_s, {u"-c:a"_s, u"libvorbis"_s}},
            {u"song.oga"_s, {u"-c:a"_s, u"flac"_s, u"-f"_s, u"ogg"_s}},
            {u"song.m4a"_s, {u"-c:a"_s, u"aac"_s}},
            {u"song.wav"_s, {u"-c:a"_s, u"pcm_s16le"_s}},
            {u"stream.aac"_s, {u"-c:a"_s, u"aac"_s, u"-f"_s, u"adts"_s}},
            {u"latm.aac"_s, {u"-c:a"_s, u"aac"_s, u"-f"_s, u"latm"_s}},
            {u"w64.wav"_s, {u"-c:a"_s, u"pcm_s16le"_s, u"-f"_s, u"w64"_s}},
            {u"rf64.wav"_s, {u"-c:a"_s, u"pcm_s16le"_s, u"-rf64"_s, u"always"_s}},
            {u"song.wv"_s, {u"-c:a"_s, u"wavpack"_s}},
            {u"variable.mp3"_s, {u"-q:a"_s, u"4"_s, u"-write_xing"_s, u"0"_s}},
        }};
        const auto* const found = std::ranges::find(in_a_file, kind, &std::pair<QString, QStringList>::first);
        if (found != in_a_file.end()) {
            encode(found->second, made);
        } else {
            const QString format = kind.section(u'.', 1);
            encode({u"-f"_s, format}, u"pipe:1"_s);
        }
        return made.toStdString();
    }

    // The same, or made of such a file's bytes.
    fs::path doubtful_song(const QString& kind) {
        const bool joined = kind == u"joined.mp3"_s || kind == u"joined.ogg"_s;
        const bool padded = kind == u"padded.mp3"_s;
        const bool gap = kind == u"gap.mp3"_s;
        const bool late = kind == u"late.mp3"_s;
        if (!joined && !padded && !gap && !late && kind != u"trimmed.m4a"_s) {
            return encoded_tone(kind);
        }
        std::ostringstream song;
        song << std::ifstream(encoded_tone(u"song."_s + kind.section(u'.', 1)), std::ios::binary).rdbuf();
        std::string bytes = song.str();
        if (joined) {
            bytes += song.str();
        } else if (padded) {
            bytes.append(padding_bytes, '\0');
        } else if (gap || late) {
            // ffmpeg writes no padding of its own: the first frame follows the tag.
            const std::size_t first_frame = bytes.find("\xff\xfb");
            bytes.replace(late ? 0 : first_frame, late ? first_frame : 0, padding_bytes, '\0');
        } else {
            // The length in the file's and the track's header and in the edit list, each behind the box's name.
            for (const auto& [box, length_at] : std::array<std::pair<std::string_view, std::size_t>, 3>{
                     {{"mvhd", 20}, {"tkhd", 24}, {"elst", 12}}}) {
                halve_number(bytes, bytes.find(box) + length_at);
            }
        }
        const fs::path made = m_work.filePath(u"made-"_s + kind).toStdString();
        std::ofstream(made, std::ios::binary) << bytes;
        return made;
    }

    fs::path saved(const QString& name, const QByteArray& bytes) {
        const fs::path file = m_work.filePath(name).toStdString();
        std::ofstream(file, std::ios::binary) << bytes.toStdString();
        return file;
    }

    // Noise, which takes many bytes, as Ogg Vorbis or Opus by the ending; `cut` then copies its pages from a place on.
    QByteArray noise_in_ogg(const QString& ending, int seconds, const QStringList& cut = {}, int channels = stereo) {
        const QString made = m_work.filePath(u"noise-%1."_s.arg(++m_noises) + ending);
        [&] { QVERIFY(run(u"ffmpeg"_s, {u"-nostdin"_s, u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s, u"-i"_s,
                                        u"anoisesrc=d=%1:c=pink:r=%2"_s.arg(seconds).arg(dvd_rate), u"-ac"_s, QString::number(channels),
                                        u"-c:a"_s, ending == u"opus"_s ? u"libopus"_s : u"libvorbis"_s, made})); }();
        QString wanted = made;
        if (!cut.isEmpty()) {
            wanted = m_work.filePath(u"cut-%1."_s.arg(m_noises) + ending);
            [&] { QVERIFY(run(u"ffmpeg"_s, QStringList{u"-nostdin"_s, u"-v"_s, u"error"_s} + cut +
                                               QStringList{u"-i"_s, made, u"-c"_s, u"copy"_s, wanted})); }();
        }
        QFile file(wanted);
        [&] { QVERIFY(file.open(QIODevice::ReadOnly)); }();
        return file.readAll();
    }

    // Two seconds of a loud tone on the left and a quiet, higher one on the right, as FLAC.
    fs::path two_tones(int bits) {
        const QString made = m_work.filePath(u"tones-%1.flac"_s.arg(bits));
        QStringList arguments{u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s, u"-i"_s,
                              u"aevalsrc=0.5*sin(2*PI*440*t)|0.1*sin(2*PI*880*t):s=%1:d=2"_s.arg(cd_rate), u"-c:a"_s, u"flac"_s,
                              u"-sample_fmt"_s, bits > cd_bits ? u"s32"_s : u"s16"_s};
        if (bits > cd_bits) {
            arguments.append({u"-bits_per_raw_sample"_s, QString::number(bits)});
        }
        arguments.append(made);
        [&] { QVERIFY(run(u"ffmpeg"_s, arguments)); }();
        return made.toStdString();
    }

    fs::path noisy_cover() {
        const QString cover = m_work.filePath(u"noise.png"_s);
        if (!QFile::exists(cover)) {
            [&] { QVERIFY(run(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s, u"-i"_s,
                                            u"color=c=red:s=%1x%1:d=1,noise=alls=100"_s.arg(noisy_picture_side),
                                            u"-frames:v"_s, u"1"_s, cover})); }();
        }
        return cover.toStdString();
    }

    fs::path covered_tone() {
        const QString song = m_work.filePath(u"covered.flac"_s);
        if (!QFile::exists(song)) {
            [&] { QVERIFY(run(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-i"_s, QStringLiteral(TIDYSTICK_TESTS "/audio/tone.flac"),
                                            u"-i"_s, QString::fromStdString(noisy_cover().string()), u"-map"_s, u"0:a"_s,
                                            u"-map"_s, u"1:v"_s, u"-c"_s, u"copy"_s, u"-disposition:v"_s, u"attached_pic"_s,
                                            song})); }();
        }
        return song.toStdString();
    }

    // An MP3 of song_seconds at 44.1 kHz behind an ID3v2.3 tag whose picture is huge_picture_bytes: beyond what the tag
    // reader hands out, and the cap of copy_pictures.
    fs::path huge_picture_mp3() {
        const fs::path source = m_work.filePath(u"huge.mp3"_s).toStdString();
        if (fs::exists(source)) {
            return source;
        }
        const fs::path plain = out("plain.mp3");
        [&] {
            QVERIFY(run(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s, u"-i"_s,
                                      u"sine=r=%1:d=%2"_s.arg(cd_rate).arg(song_seconds), u"-id3v2_version"_s, u"0"_s,
                                      QString::fromStdString(plain.string())}));
        }();
        std::string frame = "\0image/png\0\x03\0"s;
        frame.resize(frame.size() + huge_picture_bytes, '\x01');
        const std::string tag = "ID3\x03\0\0"s + syncsafe(id3_frame_header_bytes + frame.size()) + "APIC"s +
                                plain_size(frame.size()) + "\0\0"s + frame;
        std::ofstream file(source, std::ios::binary);
        const std::ifstream sound(plain, std::ios::binary);
        file << tag << sound.rdbuf();
        return source;
    }

    // An MP3 with an APE tag of the title, song_tags and an entry of the encoder's; with `id3` an ID3v2 tag of another title
    // before it.
    fs::path ape_tagged_mp3(bool id3) {
        const fs::path source = m_work.filePath(id3 ? u"both.mp3"_s : u"ape.mp3"_s).toStdString();
        fs::copy_file(TIDYSTICK_TESTS "/audio/cbr.mp3", source, fs::copy_options::overwrite_existing);
        TagLib::MPEG::File file(source.c_str(), false);
        file.strip();
        TagLib::PropertyMap tags;
        tags.insert("TITLE", TagLib::String(title.toStdString(), TagLib::String::UTF8));
        for (const auto& [key, ffmpeg_key, value] : song_tags) {
            tags.insert(key, TagLib::String(value, TagLib::String::UTF8));
        }
        tags.insert("ENCODER_DELAY", TagLib::String("576"));
        file.APETag(true)->setProperties(tags);
        int kinds = TagLib::MPEG::File::APE;
        if (id3) {
            file.ID3v2Tag(true)->setTitle("ID3");
            kinds |= TagLib::MPEG::File::ID3v2;
        }
        [&] { QVERIFY(file.save(kinds, TagLib::File::StripOthers)); }();
        return source;
    }

    static std::string syncsafe(std::size_t size) {
        std::string bytes(syncsafe_bytes, '\0');
        for (int index = syncsafe_bytes - 1; index >= 0; --index) {
            bytes.at(static_cast<std::size_t>(index)) = static_cast<char>(size & syncsafe_mask);
            size >>= syncsafe_bits;
        }
        return bytes;
    }

    static std::string plain_size(std::size_t size) {
        std::string bytes(syncsafe_bytes, '\0');
        for (int index = syncsafe_bytes - 1; index >= 0; --index) {
            bytes.at(static_cast<std::size_t>(index)) = static_cast<char>(size & byte_mask);
            size >>= byte_bits;
        }
        return bytes;
    }

    // A skip from a helper ends only the helper: the test returns on false.
    [[nodiscard]] static bool tools_or_skip() {
        if (!has_tools()) {
            QTest::qSkip("ffmpeg and ffprobe are not installed", __FILE__, __LINE__);
            return false;
        }
        return true;
    }

    fs::path out(const std::string& name) {
        const QDir folder(m_work.filePath(u"out"_s));
        folder.mkpath(u"."_s);
        return QFile::encodeName(folder.filePath(QString::fromStdString(name))).toStdString();
    }

    // A tone with a title and a cover, as FLAC of the rate and depth.
    fs::path make_song(const std::string& name, int rate, int bits) {
        const QString cover = m_work.filePath(u"cover.png"_s);
        if (!QFile::exists(cover)) {
            [&] { QVERIFY(run(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s, u"-i"_s,
                                            u"color=c=red:s=%1x%1:d=1"_s.arg(picture_side), u"-frames:v"_s, u"1"_s, cover})); }();
        }
        const fs::path song = m_work.filePath(QString::fromStdString(name)).toStdString();
        QStringList arguments{u"-v"_s, u"error"_s, u"-y"_s, u"-f"_s, u"lavfi"_s, u"-i"_s,
                              u"sine=f=440:r=%1:d=%2"_s.arg(rate).arg(song_seconds), u"-i"_s, cover, u"-map"_s, u"0:a"_s,
                              u"-map"_s, u"1:v"_s, u"-c:v"_s, u"copy"_s, u"-disposition:v"_s, u"attached_pic"_s,
                              u"-metadata"_s, u"title=%1"_s.arg(title), u"-c:a"_s, u"flac"_s, u"-sample_fmt"_s,
                              bits > cd_bits ? u"s32"_s : u"s16"_s};
        for (const auto& [key, ffmpeg_key, value] : song_tags) {
            arguments.append({u"-metadata"_s, u"%1=%2"_s.arg(QString::fromUtf8(ffmpeg_key), QString::fromUtf8(value))});
        }
        if (bits > cd_bits) {
            arguments.append({u"-bits_per_raw_sample"_s, QString::number(bits)});
        }
        arguments.append(QString::fromStdString(song.string()));
        [&] { QVERIFY(run(u"ffmpeg"_s, arguments)); }();
        return song;
    }

    QTemporaryDir m_work;
    int m_noises = 0;
};

} // namespace

// Without ffmpeg and ffprobe the conversions are skipped: a run that passes says so by exit status 77, which ctest takes
// as a skip, not as a pass.
int main(int argc, char** argv) {
    const QCoreApplication application(argc, argv);
    AudioConversionTest test;
    const int failed = QTest::qExec(&test, argc, argv);
    constexpr int skipped = 77;
    return failed == 0 && !has_tools() ? skipped : failed;
}

#include "audio_conversion_test.moc"
