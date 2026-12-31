// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>

#include <chrono>
#include <filesystem>
#include <optional>
#include <stop_token>

namespace tidystick {

// The format an audio file holds, as its contents tell it; `unknown` for one TagLib reads but this list does not name.
enum class AudioFormat { unknown, mp3, mp2, aac, alac, flac, ogg_vorbis, opus, speex, wma, wav, aiff, ape, musepack, wavpack };

// What an audio file says about itself; what it does not say, or says wrongly, stays empty.
struct AudioTags {
    AudioFormat format = AudioFormat::unknown;
    QString title;
    // 0: none.
    int disc = 0;
    int track = 0;
    std::optional<std::chrono::seconds> length;
    // Hz; 0 when not told.
    int sample_rate = 0;
    // Bits per sample of a format that tells them (FLAC, WAV, AIFF, ALAC, APE, lossless WavPack and WMA); else 0.
    int bits = 0;
    // 0 when not told.
    int channels = 0;
    // In an Ogg file, whatever its format: the tags there belong to the sound's stream.
    bool in_ogg = false;
    // In an MP4 file, as an .m4a is; an AAC stream can also be a file by itself.
    bool in_mp4 = false;

    bool operator==(const AudioTags&) const = default;
};

// The format's name as players and shops print it, the same in every language; empty for `unknown`.
[[nodiscard]] QString audio_format_name(AudioFormat format);

// By the name's ending.
[[nodiscard]] bool is_audio_name(const QString& name);
// The format the name's ending stands for, where it tells one; unknown for .m4a and .m4b, which hold AAC or ALAC, for .oga,
// which holds any format of an Ogg file, and for a name that is no audio file's.
[[nodiscard]] AudioFormat format_of_ending(const QString& name);

// Reads the format, the tags and the length of MP3, FLAC, Ogg Vorbis and Opus, MP4 (M4A, M4B), WMA, AIFF, WAV, APE,
// Musepack, WavPack and AAC with an ID3 tag, as far as TagLib does: the format taken by the contents, and by the ending
// where they tell none. Nothing for another format or a file that cannot be read. Reads little of the file, never a
// cover, and trusts none of it.
[[nodiscard]] std::optional<AudioTags> read_audio_tags(const std::filesystem::path& file);

// How long the sound of a file should last, for a check that a copy lost none of it: what the file states, and for MPEG
// audio (MP3, MP2, AAC streams), which states no length or that of its first part only, the time of all its frames, read
// one after another. What lies between them and is no tag counts as sound that was lost, at the rate of the others,
// unless that song has all the frames that its Xing header states and it stands at the file's end, or is a few zeros before
// the file's first frame. For an Ogg file, which states the time its last page ends at, the sum of all the songs joined in
// it, each from the time its own sound starts at; what is no whole page counts as lost sound too, but for a few zeros behind
// a song's last page and the part of a page that a cut file ends with. For MP4 the shorter one of the sound's length and the file's, as an editor can cut a song without
// encoding it anew.
// Nothing for a file that states no length (and one TagLib does not read, such as W64, RF64 and AAC in LATM), or after a
// stop: MPEG audio and Ogg are read to their end, which takes long for a big file.
[[nodiscard]] std::optional<std::chrono::milliseconds> read_sound_length(const std::filesystem::path& file,
                                                                         const std::stop_token& stop = {});

// What came of copying something of a song's tags into `output`. `none`: the source has nothing that can be read, that
// `output` lacks and can hold; `output` is as it was.
enum class Copied { none, copied, failed };

// Copies the pictures (the cover) of `source` into `output`, a file TagLib writes (not WAV); into MP3 as an ID3v2.3
// tag. The source is read within limits as above, though with its pictures: a picture beyond them, or a source that
// cannot be read, is left out and the copy goes on without it; so is one that makes a FLAC block of 16 MiB or more (its
// length is 24 bits) when `output` is FLAC. `copied` proves that `output` holds a picture, not that its sound is whole:
// TagLib does not tell of a write that failed, as on a full disk.
[[nodiscard]] Copied copy_pictures(const std::filesystem::path& source, const std::filesystem::path& output);

// Copies into `output`, a file TagLib writes (not WAV), what the list and TagLib read of `source` and `output` lacks: title,
// artist, album, album artist, composer, genre, date, track and disc. ffmpeg does not read every tag (an APE tag behind an
// MP3 it leaves out). What `output` has stays as it is. The source is read within the limits of read_audio_tags.
// `copied` proves that the tags were read back, not that the sound is whole, as above.
[[nodiscard]] Copied copy_missing_tags(const std::filesystem::path& source, const std::filesystem::path& output);

} // namespace tidystick
