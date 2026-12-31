// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "audio_tags.h"
#include "error.h"

#include <QString>

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace tidystick {

// The formats a song can be converted to, in the order the Convert menu lists them: MP3, AAC in an .m4a, Ogg Vorbis,
// FLAC, WAV and ALAC in an .m4a (lossless for Apple devices).
inline constexpr std::array conversion_targets{AudioFormat::mp3,  AudioFormat::aac, AudioFormat::ogg_vorbis,
                                               AudioFormat::flac, AudioFormat::wav, AudioFormat::alac};

// A sample rate or bit depth of 0 keeps the source's.
inline constexpr int as_source = 0;
// MP3 and AAC: as near to the source as most ears tell.
inline constexpr int default_kilobits = 256;
// FLAC's highest level, the smallest file; still lossless, only slower to make.
inline constexpr int highest_flac_compression = 8;

// How one format is written. A setting only lowers: a source of a lower rate or depth keeps its own. What a format has
// no use for is left at its default.
struct FormatSettings {
    // Hz.
    int sample_rate = as_source;
    // FLAC, WAV and ALAC: 16 or 24.
    int bits = as_source;
    // MP3 at a constant bit rate, AAC.
    int kilobits = default_kilobits;
    // MP3: a variable bit rate, by `quality`. Off by default, as old players misread a variable one's length.
    bool variable = false;
    // MP3 at a variable bit rate: LAME's V0 (the best) to V9. Ogg Vorbis: 0 to 10 (the best).
    int quality = 0;
    // FLAC: 0 to 8, lossless at every level; a higher one is smaller and slower to make.
    int compression = highest_flac_compression;

    bool operator==(const FormatSettings&) const = default;
};

struct Conversion {
    AudioFormat target = AudioFormat::mp3;
    FormatSettings settings;

    bool operator==(const Conversion&) const = default;
};

// The settings of every target, as they are written to the settings file and read from it.
struct ConversionSettings {
    std::array<FormatSettings, conversion_targets.size()> formats;

    ConversionSettings();
    [[nodiscard]] FormatSettings& of(AudioFormat target);
    [[nodiscard]] const FormatSettings& of(AudioFormat target) const;
    [[nodiscard]] Conversion conversion_to(AudioFormat target) const { return {target, of(target)}; }
};

[[nodiscard]] FormatSettings default_settings(AudioFormat target);

// What a format may be set to.
[[nodiscard]] std::vector<int> offered_rates(AudioFormat target);
inline constexpr std::array offered_bits{16, 24};
inline constexpr std::array offered_kilobits{128, 160, 192, 224, 256, 320};
inline constexpr int lowest_mp3_quality = 9;
inline constexpr int best_vorbis_quality = 10;

// The ending a converted file takes: .mp3, .m4a (AAC and ALAC), .ogg, .flac, .wav.
[[nodiscard]] QString conversion_ending(AudioFormat target);
[[nodiscard]] bool is_lossless_target(AudioFormat target);
// A lossy source made lossy again loses a little more: MP3, MP2, AAC, Ogg Vorbis, Opus, Speex, WMA, Musepack.
[[nodiscard]] bool is_lossy(AudioFormat format);

// The song, by what was read of its contents, is what a conversion to the format makes, so it is not converted to it. FLAC in
// an Ogg file is another kind of file than the .flac the conversion makes, and so is a bare AAC stream than the .m4a.
[[nodiscard]] bool is_converted_already(const AudioTags& song, AudioFormat target);

// What the source holds, as far as the conversion needs it.
struct SourceSound {
    AudioFormat format = AudioFormat::unknown;
    // Hz; 0 when not known.
    int sample_rate = 0;
    // Of a lossless source; 0 for a lossy one, which has none of its own.
    int bits = 0;
    // 0 when not known.
    int channels = 0;
    // Its tags belong to the sound's stream, not to the file.
    bool in_ogg = false;
};

// By the file's tags; where they tell neither a lossy format nor a depth (W64, RF64, FLAC in an MP4 file) by ffprobe, which
// comes with ffmpeg. A song it cannot tell of either counts as 24 bits deep, so that no bit is lost.
[[nodiscard]] SourceSound read_source_sound(const std::filesystem::path& file, const std::stop_token& stop = {});
// About the size of the converted file: by the song's length, rate, depth and channels
// and the target's settings, a depth its tags do not tell taken for the most; the source's own size when its length is not
// known. The write counts the real sizes.
[[nodiscard]] std::uintmax_t estimated_size(const Conversion& conversion, const AudioTags& source,
                                            std::uintmax_t source_size);
// The same for what a song states of itself, for the space the window shows and that of the computer: a damaged one can
// state a length far too long, which its own size bounds.
[[nodiscard]] std::uintmax_t likely_size(const Conversion& conversion, AudioTags source, std::uintmax_t source_size);
// The rate the converted file gets: the setting or the source's, never above the source's (kept when it is not known: 0),
// and where the format holds less, the highest it holds of the source's family (88.2 and 176.4 kHz go to 44.1 kHz's).
[[nodiscard]] int converted_rate(AudioFormat target, const FormatSettings& settings, int source_rate);
// The bit depth of a lossless target: the setting or the source's, never above the source's; 16 for a lossy source.
[[nodiscard]] int converted_bits(const FormatSettings& settings, int source_bits);
// ffmpeg's arguments, without the program's name: the first audio stream, its tags (none in WAV), no picture (the
// cover is carried by convert_song).
[[nodiscard]] std::vector<std::string> ffmpeg_arguments(const Conversion& conversion, const SourceSound& source,
                                                        const std::filesystem::path& input,
                                                        const std::filesystem::path& output);

// The program ffmpeg is on the PATH: without it nothing can be converted.
[[nodiscard]] bool can_convert();

// `failed` is about the song; the last two are about this computer, where the copy is written: its disk is full (or the
// user's share of it), or the folder cannot be written.
enum class Converted { done, failed, stopped, computer_full, computer_folder };

// What the user is told of the last two.
[[nodiscard]] Error error_of_the_computer(Converted fault);

// Writes `output` (no file may be there yet) from `source` by ffmpeg, then carries over the source's cover and the tags
// ffmpeg left out (not into WAV) and gives it the source's time. `done` means that the copy was decoded to its end and lacks none of the source's
// sound, as far as the source tells how long it is (read_sound_length) or ffmpeg complained of nothing. A file that
// ffmpeg cannot convert or read to its end, a copy that is not whole or, in a lossless format, holds fewer channels, a WAV
// of 4 GiB or more, whose header cannot state its size, a
// fault of the computer, or a stop leaves nothing at `output`. Never changes `source`.
[[nodiscard]] Converted convert_song(const std::filesystem::path& source, const Conversion& conversion,
                                     const std::filesystem::path& output, const std::stop_token& stop);

// For the program's start: a limit on the size of the user's files is answered to the write that meets it, here and in the
// programs started from here, where Linux would end them.
void survive_a_file_size_limit();

// Where converted copies wait for the write: tidystick in the user's cache folder (XDG_CACHE_HOME, else ~/.cache).
[[nodiscard]] std::filesystem::path conversion_cache();

// Removes the folders in conversion_cache() that a run that was killed left behind, and the cache folder when nothing
// else is left there. Every write calls it, converting or not.
void remove_left_conversions();

// A folder of its own in conversion_cache() for one write, removed with all in it when the object goes, and the cache
// folder with it when nothing else is left there. Removes the folders a run that was killed left behind. Throws a Refusal
// that names the computer's folder or its full disk when it cannot be made.
class ConversionFolder {
public:
    ConversionFolder();
    ~ConversionFolder();
    ConversionFolder(const ConversionFolder&) = delete;
    ConversionFolder& operator=(const ConversionFolder&) = delete;
    ConversionFolder(ConversionFolder&&) = delete;
    ConversionFolder& operator=(ConversionFolder&&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return m_path; }
    // On the disk it is on; nothing when that does not tell.
    [[nodiscard]] std::optional<std::uintmax_t> free_bytes() const;

private:
    std::filesystem::path m_path;
};

} // namespace tidystick
