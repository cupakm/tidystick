// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_conversion.h"

#include <QDir>
#include <QFile>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

namespace tidystick {
namespace {

namespace fs = std::filesystem;

constexpr std::array<int, 6> rates{44'100, 48'000, 88'200, 96'000, 176'400, 192'000};
// The two families of rates: a rate of one is the base doubled.
constexpr std::array<int, 2> rate_bases{44'100, 48'000};
// What MPEG-1, 2 and 2.5 layer III hold.
constexpr std::array<int, 9> mp3_rates{8'000, 11'025, 12'000, 16'000, 22'050, 24'000, 32'000, 44'100, 48'000};
constexpr int highest_mp3_rate = 48'000;
constexpr int highest_aac_rate = 96'000;
constexpr int highest_rate = 192'000;
// No target holds fewer bits than these, nor more than the others, which players take.
constexpr int least_bits = 16;
constexpr int most_bits = 24;
constexpr int default_vorbis_quality = 6;
// For estimated_size. libvorbis's nominal bit rates of its qualities 0 to 10, in kbit/s (Xiph, libvorbis
// documentation, for 44.1 kHz stereo).
constexpr std::array<int, 11> vorbis_kilobits{64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 500};
// LAME's V0 to V9 on music, about, in kbit/s (unsourced: averages differ by the music).
constexpr std::array<int, 10> lame_variable_kilobits{245, 225, 190, 175, 165, 130, 115, 100, 85, 65};
// What FLAC and ALAC make of music against its PCM size, about (unsourced: from 30 % for quiet speech to near 100 %
// for noise).
constexpr double lossless_share = 0.6;
constexpr int bits_per_byte = 8;
constexpr int bits_per_kilobit = 1000;
constexpr int stereo = 2;
constexpr int estimated_rate = 44'100;
constexpr auto wait_step = std::chrono::milliseconds(20);
constexpr fs::perms private_folder = fs::perms::owner_all;
constexpr std::string_view run_folder_prefix = "write-";
// ffmpeg's readers of the formats a song can have (audio_tags' endings): "mov" reads MP4 and M4A, "asf" WMA, "ogg"
// Vorbis, Opus and Speex, "mp3" MP2 too, "w64" Sony's Wave64 and "loas" AAC in LATM, both named .wav or .aac. Another
// reader, such as a playlist or a list of files, could open other files.
constexpr std::string_view song_readers = "mp3,flac,ogg,mov,wav,w64,aiff,ape,asf,wv,mpc,mpc8,aac,loas";
// A converted copy is decoded to these to measure it: one channel of 8-bit samples, so that a byte is a sample.
constexpr int measured_rate = 8'000;
constexpr std::int64_t milliseconds_a_second = 1000;
constexpr std::size_t pipe_bytes = std::size_t{64} << 10U;
// How much shorter than read_sound_length says a copy may be. The most measured on sound files: 42 ms among the files of
// tests/audio (an MP3), 45 ms for a WMA of a minute, and 206 ms for an MP3 at 8 kHz, as ffmpeg takes away the silence the
// encoder added at both ends, up to some 1700 samples, which last longer at a low rate.
constexpr std::chrono::milliseconds length_tolerance{250};
// How ffmpeg names EIO, the error of a read from a bad place: by the C library's text, untranslated as ffmpeg sets no
// language. It ends with success all the same, with the sound up to there.
constexpr std::string_view read_error_text = "Input/output error";
// ENOSPC and EDQUOT, which only its output can give.
constexpr std::array<std::string_view, 2> full_disk_texts{"No space left on device", "Disk quota exceeded"};
constexpr std::size_t longest_error_text = full_disk_texts.front().size();
// What must still fit behind a copy that failed for the fault to be the song's: more than ffmpeg and TagLib write at once.
constexpr std::size_t tried_bytes = std::size_t{64} << 10U;
constexpr mode_t private_file = 0600;
// WAV holds its sizes in 32 bits. ffmpeg writes a bigger one all the same, with a header that states no true size, and ends
// with success: a player that goes by the header stops early.
constexpr std::uintmax_t most_wav_bytes = UINT32_MAX;
// As a shell answers for a program it cannot start.
constexpr int not_started = 127;
// ffprobe's fields of a stream. A codec tells its depth in one of the last two: FLAC in the first, PCM in the second.
constexpr std::string_view rate_field = "sample_rate";
constexpr std::string_view channels_field = "channels";
constexpr std::string_view raw_bits_field = "bits_per_raw_sample";
constexpr std::string_view bits_field = "bits_per_sample";
// Another window's write may remove the empty cache folder between its making and the run's folder in it.
constexpr int folder_tries = 3;

int highest_rate_of(AudioFormat target) {
    return target == AudioFormat::mp3 ? highest_mp3_rate : target == AudioFormat::aac ? highest_aac_rate : highest_rate;
}

constexpr std::array lossy_formats{AudioFormat::mp3,  AudioFormat::mp2,   AudioFormat::aac, AudioFormat::ogg_vorbis,
                                   AudioFormat::opus, AudioFormat::speex, AudioFormat::wma, AudioFormat::musepack};

void check_target(AudioFormat target) {
    if (!std::ranges::contains(conversion_targets, target)) {
        throw std::logic_error("no conversion to that format");
    }
}

std::string number(int value) {
    return std::to_string(value);
}

bool keep_time(const fs::path& source, const fs::path& output) {
    struct stat status{};
    if (stat(source.c_str(), &status) != 0) {
        return false;
    }
    const std::array<timespec, 2> times{status.st_atim, status.st_mtim};
    return utimensat(AT_FDCWD, output.c_str(), times.data(), 0) == 0;
}

// Both ends of a pipe that no other program started meanwhile takes along.
class Pipe {
public:
    Pipe() {
        if (pipe2(m_ends.data(), O_CLOEXEC) != 0) {
            throw std::system_error(errno, std::generic_category(), "pipe2");
        }
    }
    ~Pipe() {
        close_end(m_ends.front());
        close_end(m_ends.back());
    }
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;
    Pipe(Pipe&&) = delete;
    Pipe& operator=(Pipe&&) = delete;

    [[nodiscard]] int reading() const { return m_ends.front(); }
    [[nodiscard]] int writing() const { return m_ends.back(); }
    void close_reading() { close_end(m_ends.front()); }
    void close_writing() { close_end(m_ends.back()); }

private:
    static constexpr int closed = -1;

    static void close_end(int& end) {
        if (end != closed) {
            close(std::exchange(end, closed));
        }
    }

    std::array<int, 2> m_ends{closed, closed};
};

// What one run of ffmpeg or ffprobe came to.
struct Run {
    Converted result = Converted::failed;
    // It wrote anything on its error stream.
    bool complained = false;
    bool read_failed = false;
    bool disk_full = false;
};

// Reads what is there; false once the other end is closed. poll() said that there is something, so this does not wait.
template <typename Take>
bool take_from(const Pipe& pipe, Take take) {
    std::array<char, pipe_bytes> buffer{};
    const ssize_t count = read(pipe.reading(), buffer.data(), buffer.size());
    if (count > 0) {
        take(std::string_view(buffer.data(), static_cast<std::size_t>(count)));
    }
    return count > 0 || (count < 0 && errno == EINTR);
}

// In the new process: becomes the program, which ends with the thread that started it, so that it does not go on alone when
// this program is killed. Between fork and exec only what a signal handler may call is allowed.
[[noreturn]] void become_tool(const std::vector<char*>& argv, const Pipe& output, const Pipe& errors, pid_t parent) {
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): prctl and open are such
    // It may have been killed before the first call.
    const bool tied = prctl(PR_SET_PDEATHSIG, SIGKILL) == 0 && getppid() == parent;
    const int nothing = open("/dev/null", O_RDONLY | O_CLOEXEC);
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    if (tied && nothing >= 0 && dup2(nothing, STDIN_FILENO) >= 0 && dup2(output.writing(), STDOUT_FILENO) >= 0 &&
        dup2(errors.writing(), STDERR_FILENO) >= 0) {
        execvp(argv.front(), argv.data());
    }
    _exit(not_started);
}

// Runs ffmpeg or ffprobe to its end or to a stop, and reads its two streams meanwhile; its output goes to `take_output`.
template <typename TakeOutput>
Run run_tool(const std::string& tool, const std::vector<std::string>& arguments, const std::stop_token& stop,
             TakeOutput take_output) {
    std::vector<std::string> owned{tool};
    owned.insert(owned.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    argv.reserve(owned.size() + 1);
    for (std::string& argument : owned) {
        argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    Pipe output;
    Pipe errors;
    const pid_t parent = getpid();
    const pid_t child = fork();
    if (child == 0) {
        become_tool(argv, output, errors, parent);
    }
    Run run;
    if (child < 0) {
        return run;
    }
    output.close_writing();
    errors.close_writing();
    // The end of what came before, as the text may come in two parts.
    std::string last_errors;
    const auto look_at_errors = [&run, &last_errors](std::string_view bytes) {
        run.complained = true;
        last_errors += bytes;
        run.read_failed = run.read_failed || last_errors.contains(read_error_text);
        run.disk_full = run.disk_full || std::ranges::any_of(full_disk_texts, [&last_errors](std::string_view text) {
            return last_errors.contains(text);
        });
        last_errors.erase(0, last_errors.size() - std::min(last_errors.size(), longest_error_text - 1));
    };
    int status = 0;
    while (true) {
        std::array<pollfd, 2> streams{{{.fd = output.reading(), .events = POLLIN, .revents = 0},
                                       {.fd = errors.reading(), .events = POLLIN, .revents = 0}}};
        // A closed stream (-1) is left out; with both closed this only waits.
        if (poll(streams.data(), streams.size(), static_cast<int>(wait_step.count())) > 0) {
            if (streams.front().revents != 0 && !take_from(output, take_output)) {
                output.close_reading();
            }
            if (streams.back().revents != 0 && !take_from(errors, look_at_errors)) {
                errors.close_reading();
            }
        }
        // Its last words are read before its end is asked for.
        if (output.reading() < 0 && errors.reading() < 0) {
            const pid_t ended = waitpid(child, &status, WNOHANG);
            if (ended == child) {
                break;
            }
            if (ended < 0 && errno != EINTR) {
                return run;
            }
        }
        if (stop.stop_requested()) {
            kill(child, SIGKILL);
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
            }
            run.result = Converted::stopped;
            return run;
        }
    }
    run.result = WIFEXITED(status) && WEXITSTATUS(status) == 0 ? Converted::done : Converted::failed;
    return run;
}

// A song is read as a file, whatever its path holds before a colon, and may open nothing else: a file made to look like
// a song can be a playlist that names addresses on the internet or other files.
std::vector<std::string> input_arguments(const fs::path& song) {
    return {"-hide_banner", "-loglevel", "error", "-protocol_whitelist", "file", "-format_whitelist", std::string(song_readers),
            "-i", "file:" + song.string()};
}

std::vector<std::string> song_arguments(const fs::path& song) {
    std::vector<std::string> arguments = input_arguments(song);
    arguments.insert(arguments.end(), {"-nostdin", "-map", "0:a:0"});
    return arguments;
}

// What ffprobe says of the song's first audio stream, by the names of its fields; empty when it cannot tell.
std::map<std::string, int> probed_numbers(const fs::path& song, const std::stop_token& stop) {
    std::vector<std::string> arguments = input_arguments(song);
    arguments.insert(arguments.end(),
                     {"-select_streams", "a:0", "-show_entries", "stream=" + std::string(rate_field) + "," + std::string(channels_field) +
                                                                     "," + std::string(raw_bits_field) + "," + std::string(bits_field),
                      "-of", "default=noprint_wrappers=1"});
    std::string output;
    const Run run = run_tool("ffprobe", arguments, stop, [&output](std::string_view bytes) { output += bytes; });
    std::map<std::string, int> numbers;
    if (run.result != Converted::done) {
        return numbers;
    }
    // Lines of "name=number", or "name=N/A".
    std::istringstream lines(output);
    for (std::string line; std::getline(lines, line);) {
        const std::size_t equals = std::min(line.find('='), line.size());
        int value = 0;
        const std::string_view text = std::string_view(line).substr(std::min(equals + 1, line.size()));
        if (std::from_chars(std::to_address(text.begin()), std::to_address(text.end()), value).ec == std::errc()) {
            numbers.emplace(line.substr(0, equals), value);
        }
    }
    return numbers;
}

struct Measured {
    Converted result = Converted::failed;
    std::chrono::milliseconds length{};
};

// Decodes a copy this program made from end to end, as what its header states is no proof that the sound is there.
// ffmpeg's complaints say nothing here: a cover it cannot make out is one, with the sound whole.
Measured measure_copy(const fs::path& copy, const std::stop_token& stop) {
    std::vector<std::string> arguments = song_arguments(copy);
    // One channel is taken, not mixed: mixing needs a layout ffmpeg knows.
    arguments.insert(arguments.end(), {"-af", "pan=mono|c0=c0", "-ar", number(measured_rate), "-c:a", "pcm_u8", "-f", "u8",
                                       "pipe:1"});
    std::int64_t samples = 0;
    const Run run = run_tool("ffmpeg", arguments, stop,
                             [&samples](std::string_view bytes) { samples += static_cast<std::int64_t>(bytes.size()); });
    return {.result = run.result, .length = std::chrono::milliseconds(samples * milliseconds_a_second / measured_rate)};
}

// ffmpeg ends with success also when it lost much of the sound to damage in the source, so the copy's length decides.
bool holds_the_whole_song(std::chrono::milliseconds copy, std::optional<std::chrono::milliseconds> source, bool complained) {
    if (copy.count() <= 0 || (source && copy + length_tolerance < *source)) {
        return false;
    }
    // A song that states no length, or a shorter one than its sound has, gives nothing to compare with: then ffmpeg must have
    // had nothing to complain of, which it has wherever it passes over damage.
    const bool compared = source && copy <= *source + length_tolerance;
    return compared || !complained;
}

// ALAC holds one layout of each number of channels: ffmpeg mixes another one down, and says nothing. One or two channels
// are always held, and not every file states them rightly.
bool lacks_channels(const fs::path& copy, AudioFormat target, int source_channels) {
    if (!is_lossless_target(target) || source_channels <= stereo) {
        return false;
    }
    const auto made = read_audio_tags(copy);
    return made && made->channels > 0 && made->channels < source_channels;
}

Converted computer_fault(int error) {
    // EFBIG: a limit on the size of the user's files.
    return error == ENOSPC || error == EDQUOT || error == EFBIG ? Converted::computer_full : Converted::computer_folder;
}

// Whether a copy failed for its song or for the disk it is written to, which neither ffmpeg's exit nor TagLib tells: tries
// to write behind what is there of it. The copy goes after it.
Converted fault_of_failed_copy(const fs::path& output) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open is one
    const int file = open(output.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, private_file);
    if (file < 0) {
        return computer_fault(errno);
    }
    const std::vector<char> bytes(tried_bytes);
    std::span<const char> left(bytes);
    int error = 0;
    while (!left.empty() && error == 0) {
        const ssize_t count = write(file, left.data(), left.size());
        if (count > 0) {
            left = left.subspan(static_cast<std::size_t>(count));
        } else if (count == 0 || errno != EINTR) {
            error = count == 0 ? ENOSPC : errno;
        }
    }
    // A network's disk tells only then.
    if (close(file) != 0 && error == 0) {
        error = errno;
    }
    return error == 0 ? Converted::failed : computer_fault(error);
}

Converted make_copy(const fs::path& source, const Conversion& conversion, const fs::path& output, const std::stop_token& stop) {
    const SourceSound sound = read_source_sound(source, stop);
    const Run run = run_tool("ffmpeg", ffmpeg_arguments(conversion, sound, source, output), stop, [](std::string_view) {});
    if (run.disk_full) {
        return Converted::computer_full;
    }
    if (run.result != Converted::done) {
        return run.result;
    }
    std::error_code unknown;
    if (run.read_failed || !fs::is_regular_file(output, unknown) || lacks_channels(output, conversion.target, sound.channels)) {
        return Converted::failed;
    }
    if (conversion.target == AudioFormat::wav && fs::file_size(output, unknown) > most_wav_bytes) {
        return Converted::failed;
    }
    const Measured copy = measure_copy(output, stop);
    if (copy.result != Converted::done) {
        return copy.result;
    }
    const std::optional<std::chrono::milliseconds> length = read_sound_length(source, stop);
    if (stop.stop_requested()) {
        return Converted::stopped;
    }
    if (!holds_the_whole_song(copy.length, length, run.complained)) {
        return Converted::failed;
    }
    if (conversion.target != AudioFormat::wav) {
        const Copied pictures = copy_pictures(source, output);
        const Copied tags = pictures == Copied::failed ? Copied::failed : copy_missing_tags(source, output);
        if (tags == Copied::failed) {
            return Converted::failed;
        }
        if (pictures == Copied::copied || tags == Copied::copied) {
            // TagLib moves the sound to make room, and says nothing when that fails, as on a full disk.
            const Measured tagged = measure_copy(output, stop);
            if (tagged.result != Converted::done) {
                return tagged.result;
            }
            if (tagged.length != copy.length) {
                return Converted::failed;
            }
        }
    }
    return keep_time(source, output) ? Converted::done : Converted::failed;
}

} // namespace

ConversionSettings::ConversionSettings() {
    for (std::size_t at = 0; at < conversion_targets.size(); ++at) {
        formats.at(at) = default_settings(conversion_targets.at(at));
    }
}

FormatSettings& ConversionSettings::of(AudioFormat target) {
    const auto* const found = std::ranges::find(conversion_targets, target);
    if (found == conversion_targets.end()) {
        throw std::logic_error("no conversion to that format");
    }
    return formats.at(static_cast<std::size_t>(found - conversion_targets.begin()));
}

const FormatSettings& ConversionSettings::of(AudioFormat target) const {
    return const_cast<ConversionSettings&>(*this).of(target); // NOLINT(cppcoreguidelines-pro-type-const-cast): one lookup
}

FormatSettings default_settings(AudioFormat target) {
    FormatSettings settings;
    if (target == AudioFormat::ogg_vorbis) {
        settings.quality = default_vorbis_quality;
    }
    return settings;
}

std::vector<int> offered_rates(AudioFormat target) {
    std::vector<int> offered;
    std::ranges::copy_if(rates, std::back_inserter(offered), [target](int rate) { return rate <= highest_rate_of(target); });
    return offered;
}

QString conversion_ending(AudioFormat target) {
    check_target(target);
    return target == AudioFormat::mp3          ? QStringLiteral(".mp3")
           : target == AudioFormat::ogg_vorbis ? QStringLiteral(".ogg")
           : target == AudioFormat::flac       ? QStringLiteral(".flac")
           : target == AudioFormat::wav        ? QStringLiteral(".wav")
                                               : QStringLiteral(".m4a");
}

AudioFormat format_of_ending(const QString& name) {
    const QString ending = name.sliced(std::max<qsizetype>(name.lastIndexOf(u'.'), 0)).toLower();
    static const std::array<std::pair<QLatin1StringView, AudioFormat>, 12> endings{{
        {QLatin1StringView(".mp3"), AudioFormat::mp3},     {QLatin1StringView(".mp2"), AudioFormat::mp2},
        {QLatin1StringView(".aac"), AudioFormat::aac},     {QLatin1StringView(".flac"), AudioFormat::flac},
        {QLatin1StringView(".ogg"), AudioFormat::ogg_vorbis}, {QLatin1StringView(".opus"), AudioFormat::opus},
        {QLatin1StringView(".wma"), AudioFormat::wma},     {QLatin1StringView(".wav"), AudioFormat::wav},
        {QLatin1StringView(".aiff"), AudioFormat::aiff},   {QLatin1StringView(".ape"), AudioFormat::ape},
        {QLatin1StringView(".mpc"), AudioFormat::musepack}, {QLatin1StringView(".wv"), AudioFormat::wavpack},
    }};
    const auto* const found = std::ranges::find(endings, ending, [](const auto& pair) { return QString(pair.first); });
    return found == endings.end() ? AudioFormat::unknown : found->second;
}

bool is_lossless_target(AudioFormat target) {
    return target == AudioFormat::flac || target == AudioFormat::wav || target == AudioFormat::alac;
}

bool is_lossy(AudioFormat format) {
    return std::ranges::contains(lossy_formats, format);
}

SourceSound read_source_sound(const fs::path& file, const std::stop_token& stop) {
    // Through the tag reader's limits: the file may be the stick's, and anything.
    const AudioTags tags = read_audio_tags(file).value_or(AudioTags{});
    SourceSound sound{.format = tags.format,
                      .sample_rate = tags.sample_rate,
                      .bits = is_lossy(tags.format) ? 0 : tags.bits,
                      .channels = tags.channels,
                      .in_ogg = tags.in_ogg};
    // WavPack without a depth is its lossy kind.
    if (sound.bits > 0 || is_lossy(tags.format) || tags.format == AudioFormat::wavpack) {
        return sound;
    }
    const std::map<std::string, int> probed = probed_numbers(file, stop);
    const auto number_of = [&probed](std::string_view field) {
        const auto found = probed.find(std::string(field));
        return found == probed.end() ? 0 : found->second;
    };
    sound.sample_rate = sound.sample_rate > 0 ? sound.sample_rate : number_of(rate_field);
    sound.channels = sound.channels > 0 ? sound.channels : number_of(channels_field);
    sound.bits = probed.empty() ? most_bits : std::max(number_of(raw_bits_field), number_of(bits_field));
    return sound;
}

int converted_rate(AudioFormat target, const FormatSettings& settings, int source_rate) {
    // A rate that could not be read is kept, as a setting could raise it.
    if (source_rate <= 0) {
        return as_source;
    }
    const bool keeps_source = settings.sample_rate == as_source || settings.sample_rate > source_rate;
    int rate = keeps_source ? source_rate : settings.sample_rate;
    const int highest = highest_rate_of(target);
    if (rate > highest) {
        const auto* const base = std::ranges::find_if(rate_bases, [rate](int one) { return rate % one == 0; });
        int lowered = highest;
        if (base != rate_bases.end()) {
            for (lowered = *base; lowered * 2 <= highest; lowered *= 2) {
            }
        }
        rate = lowered;
    }
    if (target == AudioFormat::mp3 && !std::ranges::contains(mp3_rates, rate)) {
        // The nearest below it, or the lowest.
        int below = mp3_rates.front();
        for (const int one : mp3_rates) {
            below = one < rate ? one : below;
        }
        rate = below;
    }
    return rate;
}

int converted_bits(const FormatSettings& settings, int source_bits) {
    const int source = source_bits <= 0 ? least_bits : std::clamp(source_bits, least_bits, most_bits);
    return settings.bits == as_source ? source : std::min(settings.bits, source);
}

std::uintmax_t estimated_size(const Conversion& conversion, const AudioTags& source, std::uintmax_t source_size) {
    if (!source.length || source.length->count() <= 0) {
        return source_size;
    }
    const auto seconds = static_cast<double>(source.length->count());
    const FormatSettings& settings = conversion.settings;
    const auto bytes_at = [seconds](int kilobits) {
        return static_cast<std::uintmax_t>(seconds * kilobits * bits_per_kilobit / bits_per_byte);
    };
    if (conversion.target == AudioFormat::mp3) {
        return bytes_at(settings.variable ? lame_variable_kilobits.at(static_cast<std::size_t>(
                                                std::clamp(settings.quality, 0, lowest_mp3_quality)))
                                          : settings.kilobits);
    }
    if (conversion.target == AudioFormat::aac) {
        return bytes_at(settings.kilobits);
    }
    if (conversion.target == AudioFormat::ogg_vorbis) {
        return bytes_at(vorbis_kilobits.at(static_cast<std::size_t>(std::clamp(settings.quality, 0, best_vorbis_quality))));
    }
    const int rate = converted_rate(conversion.target, settings, source.sample_rate);
    // As read_source_sound takes it, but without asking ffprobe: of a FLAC in an MP4 file TagLib tells no depth. WavPack
    // without a depth is its lossy kind.
    const bool untold = source.bits <= 0 && source.format != AudioFormat::wavpack;
    const int bits = converted_bits(settings, is_lossy(source.format) ? 0 : untold ? most_bits : source.bits);
    const double pcm = seconds * (rate == as_source ? estimated_rate : rate) *
                       (source.channels > 0 ? source.channels : stereo) * bits / bits_per_byte;
    return static_cast<std::uintmax_t>(conversion.target == AudioFormat::wav ? pcm : pcm * lossless_share);
}

std::vector<std::string> ffmpeg_arguments(const Conversion& conversion, const SourceSound& source, const fs::path& input,
                                          const fs::path& output) {
    const FormatSettings& settings = conversion.settings;
    const AudioFormat target = conversion.target;
    std::vector<std::string> arguments = song_arguments(input);
    // Ogg keeps its comments with the stream; WAV gets none.
    arguments.insert(arguments.end(), {"-map_metadata", target == AudioFormat::wav ? "-1" : source.in_ogg ? "0:s:a:0" : "0"});
    if (const int rate = converted_rate(target, settings, source.sample_rate); rate != as_source && rate != source.sample_rate) {
        arguments.insert(arguments.end(), {"-ar", number(rate)});
    }
    const bool deep = converted_bits(settings, source.bits) > least_bits;
    check_target(target);
    std::string muxer;
    if (target == AudioFormat::mp3) {
        arguments.insert(arguments.end(), {"-c:a", "libmp3lame"});
        if (settings.variable) {
            arguments.insert(arguments.end(), {"-q:a", number(settings.quality)});
        } else {
            arguments.insert(arguments.end(), {"-b:a", number(settings.kilobits) + "k"});
        }
        arguments.insert(arguments.end(), {"-id3v2_version", "3"});
        muxer = "mp3";
    } else if (target == AudioFormat::aac) {
        arguments.insert(arguments.end(), {"-c:a", "aac", "-b:a", number(settings.kilobits) + "k"});
        if (source.format == AudioFormat::speex) {
            // ffmpeg's Speex decoder names only the number of channels, and the AAC encoder asks for their layout.
            arguments.insert(arguments.end(), {"-af", "aformat=channel_layouts=mono|stereo"});
        }
        muxer = "ipod";
    } else if (target == AudioFormat::ogg_vorbis) {
        arguments.insert(arguments.end(), {"-c:a", "libvorbis", "-q:a", number(settings.quality)});
        muxer = "ogg";
    } else if (target == AudioFormat::flac) {
        arguments.insert(arguments.end(), {"-c:a", "flac", "-compression_level", number(settings.compression),
                                           "-sample_fmt", deep ? "s32" : "s16"});
        if (deep) {
            arguments.insert(arguments.end(), {"-bits_per_raw_sample", number(most_bits)});
        }
        if (source.in_ogg) {
            // The time of songs joined to one Ogg file steps back where the next one starts, of which ffmpeg 9.1's FLAC
            // writer complains, though no sound is lost: a packet starts no earlier than the one before it ends. No filter
            // of the sound: ffmpeg starts those anew where the rate or the channels change.
            arguments.insert(arguments.end(), {"-bsf:a", R"(setts=ts=if(N\,max(TS\,PREV_OUTPTS+PREV_OUTDURATION)\,TS))"});
        }
        muxer = "flac";
    } else if (target == AudioFormat::wav) {
        // Without the program's name in a chunk of its own.
        arguments.insert(arguments.end(), {"-c:a", deep ? "pcm_s24le" : "pcm_s16le", "-fflags", "+bitexact"});
        muxer = "wav";
    } else {
        arguments.insert(arguments.end(), {"-c:a", "alac", "-sample_fmt", deep ? "s32p" : "s16p"});
        muxer = "ipod";
    }
    // Never over a file that is there.
    arguments.insert(arguments.end(), {"-n", "-f", muxer, "file:" + output.string()});
    return arguments;
}

bool can_convert() {
    const char* const path = std::getenv("PATH"); // NOLINT(concurrency-mt-unsafe): nothing here sets it
    if (path == nullptr) {
        return false;
    }
    const std::string_view folders(path);
    for (std::size_t start = 0; start <= folders.size();) {
        const std::size_t end = std::min(folders.find(':', start), folders.size());
        const fs::path folder(folders.substr(start, end - start));
        if (!folder.empty() && access((folder / "ffmpeg").c_str(), X_OK) == 0) {
            return true;
        }
        start = end + 1;
    }
    return false;
}

Converted convert_song(const fs::path& source, const Conversion& conversion, const fs::path& output,
                       const std::stop_token& stop) {
    Converted result = make_copy(source, conversion, output, stop);
    if (result == Converted::failed) {
        result = fault_of_failed_copy(output);
    }
    if (result != Converted::done) {
        std::error_code ignored;
        fs::remove(output, ignored);
    }
    return result;
}

Error error_of_the_computer(Converted fault) {
    if (fault == Converted::computer_full) {
        return {ErrorKind::computer_full};
    }
    return {ErrorKind::computer_folder, conversion_cache().string()};
}

void survive_a_file_size_limit() {
    static_cast<void>(std::signal(SIGXFSZ, SIG_IGN));
}

fs::path conversion_cache() {
    const char* const cache = std::getenv("XDG_CACHE_HOME"); // NOLINT(concurrency-mt-unsafe): nothing here sets it
    // The specification ignores a path that is not absolute.
    const fs::path base = cache != nullptr && fs::path(cache).is_absolute()
                              ? fs::path(cache)
                              : fs::path(QFile::encodeName(QDir::homePath()).toStdString()) / ".cache";
    return base / "tidystick";
}

void remove_left_conversions() {
    const fs::path cache = conversion_cache();
    // Tidying up only: nothing here fails a write; what is left goes at a later one.
    std::error_code failure;
    fs::directory_iterator folders(cache, failure);
    // What a run that was killed left; another window's run is still going.
    for (; !failure && folders != fs::directory_iterator(); folders.increment(failure)) {
        const std::string name = folders->path().filename().string();
        if (!name.starts_with(run_folder_prefix)) {
            continue;
        }
        const std::string_view digits = std::string_view(name).substr(run_folder_prefix.size());
        pid_t owner = 0;
        const char* const last = std::to_address(digits.end());
        const auto [end, unreadable] = std::from_chars(std::to_address(digits.begin()), last, owner);
        // write-<pid>-XXXXXX: a number, then the dash.
        if (unreadable == std::errc() && end != last && *end == '-' && owner > 0 && kill(owner, 0) != 0 &&
            errno == ESRCH) {
            std::error_code ignored;
            fs::remove_all(folders->path(), ignored);
        }
    }
    // Only when empty.
    std::error_code ignored;
    fs::remove(cache, ignored);
}

ConversionFolder::ConversionFolder() {
    remove_left_conversions();
    const fs::path cache = conversion_cache();
    for (int attempt = 1;; ++attempt) {
        std::error_code failure;
        fs::create_directories(cache, failure);
        if (!failure) {
            fs::permissions(cache, private_folder, failure);
        }
        std::string pattern = (cache / (std::string(run_folder_prefix) + number(getpid()) + "-XXXXXX")).string();
        if (!failure && mkdtemp(pattern.data()) != nullptr) {
            m_path = pattern;
            return;
        }
        if (!failure) {
            failure = std::error_code(errno, std::generic_category());
        }
        if (failure != std::errc::no_such_file_or_directory || attempt == folder_tries) {
            throw Refusal(error_of_the_computer(computer_fault(failure.value())));
        }
    }
}

std::optional<std::uintmax_t> ConversionFolder::free_bytes() const {
    struct statvfs system{};
    if (statvfs(m_path.c_str(), &system) != 0 || system.f_blocks == 0) {
        return std::nullopt;
    }
    return std::uintmax_t{system.f_bavail} * system.f_frsize;
}

ConversionFolder::~ConversionFolder() {
    std::error_code ignored;
    fs::remove_all(m_path, ignored);
    // Only when empty: another window may be converting.
    fs::remove(m_path.parent_path(), ignored);
}

} // namespace tidystick
