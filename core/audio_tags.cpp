// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The tags themselves are read by TagLib (LGPL-2.1 or MPL-1.1); this file only opens the file so that nothing can be
// written to it and pictures are not read, and turns what TagLib found into AudioTags.
#include "audio_tags.h"

#include "drive_names.h"

#include <QFile>

#include <taglib/aifffile.h>
#include <taglib/aiffproperties.h>
#include <taglib/apefile.h>
#include <taglib/apefooter.h>
#include <taglib/apeproperties.h>
#include <taglib/asffile.h>
#include <taglib/asfproperties.h>
#include <taglib/audioproperties.h>
#include <taglib/fileref.h>
#include <taglib/flacfile.h>
#include <taglib/flacproperties.h>
#include <taglib/id3v2header.h>
#include <taglib/mp4atom.h>
#include <taglib/mp4file.h>
#include <taglib/mp4properties.h>
#include <taglib/mpcfile.h>
#include <taglib/mpegfile.h>
#include <taglib/mpegheader.h>
#include <taglib/mpegproperties.h>
#include <taglib/oggfile.h>
#include <taglib/oggflacfile.h>
#include <taglib/opusfile.h>
#include <taglib/speexfile.h>
#include <taglib/vorbisfile.h>
#include <taglib/wavfile.h>
#include <taglib/wavpackfile.h>
#include <taglib/wavpackproperties.h>
#include <taglib/wavproperties.h>
#include <taglib/xingheader.h>
#include <taglib/tag.h>
#include <taglib/tbytevector.h>
#include <taglib/tdebuglistener.h>
#include <taglib/tfilestream.h>
#include <taglib/tiostream.h>
#include <taglib/tpropertymap.h>
#include <taglib/tstring.h>
#include <taglib/tstringlist.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <numeric>
#include <optional>
#include <ranges>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tidystick {
namespace {

// The endings of audio files, each with the format it stands for; unknown where only the contents tell it.
constexpr std::array<std::pair<QLatin1StringView, AudioFormat>, 16> audio_endings{{
    {QLatin1StringView(".mp3"), AudioFormat::mp3},      {QLatin1StringView(".mp2"), AudioFormat::mp2},
    {QLatin1StringView(".aac"), AudioFormat::aac},      {QLatin1StringView(".m4a"), AudioFormat::unknown},
    {QLatin1StringView(".m4b"), AudioFormat::unknown},  {QLatin1StringView(".flac"), AudioFormat::flac},
    {QLatin1StringView(".ogg"), AudioFormat::ogg_vorbis}, {QLatin1StringView(".oga"), AudioFormat::unknown},
    {QLatin1StringView(".opus"), AudioFormat::opus},    {QLatin1StringView(".wma"), AudioFormat::wma},
    {QLatin1StringView(".wav"), AudioFormat::wav},      {QLatin1StringView(".aif"), AudioFormat::aiff},
    {QLatin1StringView(".aiff"), AudioFormat::aiff},    {QLatin1StringView(".ape"), AudioFormat::ape},
    {QLatin1StringView(".mpc"), AudioFormat::musepack}, {QLatin1StringView(".wv"), AudioFormat::wavpack},
}};
// Those that TagLib reads as MPEG by the ending.
constexpr std::array mpeg_formats{AudioFormat::mp3, AudioFormat::mp2, AudioFormat::aac};
// What TagLib may take of one file. It reads a tag, a FLAC block, an MP4 item and an ID3 picture whole, and a cover is
// some 100 KB to a few MB, so a field above `most_field` is not read: its bytes come back as zeros, which every reader
// takes as an empty picture or padding. A USB 2 stick delivers some 30 MB a second. `most_bytes_read` caps what is
// read from the file in all (an Ogg comment is read page by page, covers inside it too); `most_bytes_given` caps what
// is handed out, zeros included, as TagLib holds a picture in memory.
constexpr std::size_t most_field = std::size_t{64} << 10U;
constexpr std::size_t most_bytes_read = std::size_t{8} << 20U;
constexpr std::size_t most_bytes_given = std::size_t{32} << 20U;
// For copying the pictures: what is read and handed out of a source's tags at most, its pictures included.
constexpr std::size_t most_picture_bytes = std::size_t{64} << 20U;
// A FLAC metadata block is at most 2^24 - 1 bytes long (its length is 24 bits), and a picture block holds 32 bytes of
// fields besides the picture, its MIME type and its description. TagLib 2.0 writes a longer block with its length cut,
// which leaves the file unreadable, so a picture that does not fit is left out.
constexpr std::size_t flac_block_most_bytes = (std::size_t{1} << 24U) - 1;
constexpr std::size_t flac_picture_fields_bytes = 32;
// ID3v2 (id3.org, "ID3 tag version 2.4.0 - Main Structure" and 2.3.0, 2.2.0): the header, and a frame's.
constexpr std::string_view id3_marker_text = "ID3";
constexpr TagLib::offset_t id3_header_bytes = 10;
constexpr std::size_t id3_frame_header_bytes = 10;
constexpr std::size_t id3_old_frame_header_bytes = 6;
constexpr std::size_t id3_id_bytes = 4;
constexpr std::size_t id3_old_id_bytes = 3;
constexpr TagLib::offset_t id3_size_offset = 6;
constexpr unsigned int id3_size_bytes = 4;
constexpr unsigned int id3_old_size_bytes = 3;
constexpr std::size_t id3_safe_size_limit = 127;
constexpr std::size_t id3_version_offset = 3;
constexpr std::size_t id3_flags_offset = 5;
constexpr unsigned char id3_unsynchronised = 0x80;
constexpr unsigned char id3_has_extended_header = 0x40;
constexpr unsigned char id3_syncsafe_mask = 0x7f;
constexpr unsigned char id3_syncsafe_bits = 7;
constexpr int id3_oldest = 2;
constexpr int id3_newest = 4;
constexpr int id3_syncsafe_version = 4;
constexpr int id3_old_version = 2;
// An APE tag (the Monkey's Audio tag file format 2.0): a footer of 32 bytes at the file's end (or before an ID3v1 tag),
// and items of value size, flags, key, a zero byte and the value.
constexpr std::string_view ape_marker_text = "APETAGEX";
constexpr TagLib::offset_t ape_footer_bytes = 32;
constexpr TagLib::offset_t id3v1_bytes = 128;
constexpr std::size_t ape_size_offset = 12;
constexpr std::size_t ape_count_offset = 16;
constexpr std::size_t ape_item_header_bytes = 8;
constexpr unsigned int ape_field_bytes = 4;
constexpr std::size_t ape_flags_offset = 4;
constexpr std::size_t ape_longest_key_bytes = 255;
constexpr std::uint32_t ape_item_kind_mask = 0x6;
constexpr std::uint32_t ape_item_binary = 0x2;
// RIFF and AIFF files: a header of 12 bytes, then chunks of a name and a size of four bytes each, padded to even.
constexpr std::size_t riff_header_bytes = 12;
constexpr std::size_t riff_chunk_header_bytes = 8;
constexpr std::size_t riff_form_bytes = 4;
// The frames and items of a tag looked at for their size; a tag of more is read as it is.
constexpr std::size_t most_frames = 4096;
constexpr int most_number = 9999;
constexpr std::int64_t milliseconds_a_second = 1000;
constexpr std::int64_t longest_seconds = std::int64_t{1000} * 3600;
constexpr const char* disc_property = "DISCNUMBER";
constexpr const char* track_property = "TRACKNUMBER";
constexpr const char* title_property = "TITLE";
constexpr const char* artist_property = "ARTIST";
constexpr const char* album_property = "ALBUM";
constexpr const char* genre_property = "GENRE";
constexpr const char* date_property = "DATE";
// What copy_missing_tags carries: what players show. Others may be about the source's own encoding, such as iTunes' count
// of the silence at both ends, and wrong for the copy.
constexpr std::array carried_properties{title_property, artist_property, album_property, "ALBUMARTIST", "COMPOSER",
                                        genre_property, date_property,   track_property, disc_property};
constexpr qsizetype year_digits = 4;
constexpr int first_full_year = 1000;
constexpr const char* no_name = "";
// MPEG audio layers (ISO/IEC 11172-3): layer II is MP2, layer III MP3; TagLib's layer of a file without a frame is 0.
constexpr int mpeg_layer_1 = 1;
constexpr int mpeg_layer_2 = 2;
constexpr int mpeg_layer_3 = 3;
// An MPEG frame starts with eleven set bits; TagLib's reading of its header takes four bytes.
constexpr unsigned char mpeg_sync_first = 0xff;
constexpr unsigned char mpeg_sync_second = 0xe0;
constexpr int mpeg_header_bytes = 4;
// What is looked through at once for the next frame or page.
constexpr std::size_t search_bytes = std::size_t{64} << 10U;
// An AAC stream in LATM starts with eleven other bits.
constexpr unsigned char latm_sync_first = 0x56;
constexpr unsigned char latm_sync_second = 0xe0;
// An ID3v1 tag (128 bytes) starts so.
constexpr std::string_view id3v1_marker_text = "TAG";
// A Lyrics3 tag ends with one of these: version 2 with the size of what is before that size, in six digits, version 1
// with nothing, as it is short.
constexpr std::string_view lyrics_start_text = "LYRICSBEGIN";
constexpr std::string_view lyrics_2_end_text = "LYRICS200";
constexpr std::string_view lyrics_1_end_text = "LYRICSEND";
constexpr TagLib::offset_t lyrics_size_digits = 6;
constexpr TagLib::offset_t most_lyrics_1_bytes = 5100 + static_cast<TagLib::offset_t>(lyrics_start_text.size() + lyrics_1_end_text.size());
// An Ogg page (RFC 3533, section 6): a header with its fields at these places, the size of each piece of a packet in a byte
// (a packet ends with the first piece that is not full), then the pieces. Its clock is that of the last packet that ends on
// it, or none. The checksum is taken with its own four bytes as zeros.
constexpr std::string_view ogg_marker_text = "OggS";
constexpr unsigned int ogg_header_bytes = 27;
constexpr unsigned int ogg_version_at = 4;
constexpr unsigned int ogg_flags_at = 5;
constexpr unsigned int ogg_clock_at = 6;
constexpr unsigned int ogg_stream_at = 14;
constexpr unsigned int ogg_checksum_at = 22;
constexpr unsigned int ogg_pieces_at = 26;
constexpr unsigned char ogg_continues_a_packet = 0x01;
constexpr unsigned char ogg_first_of_a_stream = 0x02;
constexpr unsigned char ogg_last_of_a_stream = 0x04;
constexpr std::int64_t ogg_no_clock = -1;
constexpr unsigned char ogg_full_piece = 255;
constexpr std::uint32_t ogg_checksum_polynomial = 0x04c11db7;
constexpr std::uint32_t top_bit = std::uint32_t{1} << 31U;
constexpr unsigned int top_byte_shift = 24;
constexpr std::size_t byte_values = 256;
// The first packet of a stream names its codec. Vorbis I, section 4.2.2: the rate, and the sizes of the short and the long
// block as powers of two in one byte.
constexpr std::string_view vorbis_marker_text{"\x01vorbis", 7};
constexpr unsigned int vorbis_rate_at = 12;
constexpr unsigned int vorbis_blocks_at = 28;
constexpr unsigned int vorbis_long_block_shift = 4;
// Opus (RFC 7845, section 5.1): its clock counts 48,000 a second, and the first samples are not played.
constexpr std::string_view opus_marker_text = "OpusHead";
constexpr unsigned int opus_skipped_at = 10;
constexpr int opus_rate = 48'000;
// Speex (the Speex manual, the header packet of an Ogg file).
constexpr std::string_view speex_marker_text = "Speex   ";
constexpr unsigned int speex_rate_at = 36;
constexpr unsigned int speex_frame_at = 56;
constexpr unsigned int speex_frames_at = 64;
constexpr unsigned int speex_header_bytes = 80;
constexpr int most_speex_samples = 640 * 10;
// FLAC (RFC 9639, sections 10.1 and 8.2): the most samples of a frame, and the rate in twenty bits.
constexpr std::string_view ogg_flac_marker_text{"\x7f" "FLAC", 5};
constexpr unsigned int flac_most_samples_at = 19;
constexpr unsigned int flac_rate_at = 27;
constexpr unsigned int flac_rate_bytes = 3;
constexpr unsigned int flac_rate_shift = 4;
// Where the header of an MP4 file ("mvhd") holds its ticks a second and its length in them, by its version.
constexpr unsigned int movie_version_at = 8;
constexpr unsigned int movie_ticks_at = 20;
constexpr unsigned int movie_ticks_at_1 = 28;
constexpr unsigned int movie_ticks_bytes = 4;
constexpr TagLib::offset_t movie_header_bytes = 40;

const std::pair<QLatin1StringView, AudioFormat>* audio_ending_of(const QString& name) {
    const QString ending = ending_of(name);
    const auto* const found = std::ranges::find_if(
        audio_endings, [&ending](const auto& known) { return ending.compare(known.first, Qt::CaseInsensitive) == 0; });
    return found == audio_endings.end() ? nullptr : found;
}

// The format of a file whose ending makes TagLib read it as MPEG; unknown for any other.
AudioFormat mpeg_format_of_ending(const std::filesystem::path& file) {
    const AudioFormat named = format_of_ending(QFile::decodeName(file.filename().c_str()));
    return std::ranges::contains(mpeg_formats, named) ? named : AudioFormat::unknown;
}

// A damaged file makes TagLib say so on the standard error stream; the list has no use for that.
class NoMessages final : public TagLib::DebugListener {
public:
    void printMessage(const TagLib::String& /*message*/) override {}
};

struct Range {
    TagLib::offset_t begin = 0;
    TagLib::offset_t end = 0;

    [[nodiscard]] std::size_t size() const { return static_cast<std::size_t>(end - begin); }
};

// A tag whose items were walked: where its body lies, and the big items in it.
struct WalkedTag {
    Range body;
    std::vector<Range> big;
};

// A file for reading only, that hands out less than TagLib asks for, as the limits above say. A read it refuses
// comes back empty, which every reader of TagLib takes as a file it cannot go on with; nothing is allocated for it.
class LimitedStream final : public TagLib::IOStream {
public:
    // What is read of the file: the tags without their pictures and big items, or the tags whole, pictures included,
    // within most_picture_bytes.
    enum class Reach : std::uint8_t { tags, pictures };

    explicit LimitedStream(const std::filesystem::path& path, Reach reach = Reach::tags)
        : m_name(path.string()), m_file(path.c_str(), true), m_length(m_file.length()), m_whole(reach == Reach::pictures),
          m_most_read(m_whole ? most_picture_bytes : most_bytes_read),
          m_most_given(m_whole ? most_picture_bytes : most_bytes_given), m_read_left(m_most_read),
          m_given_left(m_most_given) {
        if (m_file.isOpen() && !m_whole) {
            find_tags();
            m_file.seek(0);
        }
    }

    [[nodiscard]] bool opened() const { return m_file.isOpen(); }

    // Without its name TagLib tells the format by the contents; with it, by the ending first.
    [[nodiscard]] TagLib::FileName name() const override { return m_named ? m_name.c_str() : no_name; }

    // For another try on the file: named or not, from its start, with the limits of a new file.
    void start_over(bool named) {
        m_named = named;
        m_read_left = m_most_read;
        m_given_left = m_most_given;
        m_file.seek(0);
        m_file.clear();
    }

    TagLib::ByteVector readBlock(std::size_t length) override {
        const TagLib::offset_t begin = m_file.tell();
        const std::size_t count = std::min(length, static_cast<std::size_t>(std::max<TagLib::offset_t>(m_length - begin, 0)));
        if (count == 0 || count > m_given_left) {
            return {};
        }
        const std::vector<Range> parts = parts_to_read({begin, begin + static_cast<TagLib::offset_t>(count)});
        const std::size_t real = std::transform_reduce(parts.begin(), parts.end(), std::size_t{0}, std::plus<>(),
                                                       [](const Range& part) { return part.size(); });
        if (real > m_read_left) {
            return {};
        }
        m_given_left -= count;
        m_read_left -= real;
        TagLib::ByteVector block(static_cast<unsigned int>(count), 0);
        for (const Range& part : parts) {
            m_file.seek(part.begin);
            const TagLib::ByteVector data = m_file.readBlock(part.size());
            if (data.size() != part.size()) {
                return {};
            }
            std::ranges::copy(data, block.begin() + (part.begin - begin));
        }
        m_file.seek(begin + static_cast<TagLib::offset_t>(count));
        return block;
    }

    // Nothing here writes: the file is open for reading, and these only say so.
    void writeBlock(const TagLib::ByteVector& /*data*/) override {}
    void insert(const TagLib::ByteVector& /*data*/, TagLib::offset_t /*start*/, std::size_t /*replace*/) override {}
    void removeBlock(TagLib::offset_t /*start*/, std::size_t /*length*/) override {}
    void truncate(TagLib::offset_t /*length*/) override {}

    [[nodiscard]] bool readOnly() const override { return true; }
    [[nodiscard]] bool isOpen() const override { return m_file.isOpen(); }
    void seek(TagLib::offset_t offset, Position from) override { m_file.seek(offset, from); }
    void clear() override { m_file.clear(); }
    [[nodiscard]] TagLib::offset_t tell() const override { return m_file.tell(); }
    TagLib::offset_t length() override { return m_length; }

private:
    // What of a block is read from the file: all of it, or the first `most_field` bytes of a big one. The body of a tag
    // whose items are known is read but for its big items that are not text (pictures, lyrics).
    [[nodiscard]] std::vector<Range> parts_to_read(const Range block) const {
        if (m_whole) {
            return {block};
        }
        const auto walked = std::ranges::find_if(m_tags, [&block](const WalkedTag& tag) {
            return tag.body.begin == block.begin && tag.body.end == block.end;
        });
        if (walked == m_tags.end()) {
            return {{block.begin, std::min<TagLib::offset_t>(block.end, block.begin + static_cast<TagLib::offset_t>(most_field))}};
        }
        std::vector<Range> parts;
        TagLib::offset_t from = block.begin;
        for (const Range& big : walked->big) {
            if (big.begin > from) {
                parts.push_back({from, big.begin});
            }
            from = big.end;
        }
        if (from < block.end) {
            parts.push_back({from, block.end});
        }
        return parts;
    }

    [[nodiscard]] TagLib::ByteVector bytes_at(TagLib::offset_t offset, std::size_t count) {
        if (offset < 0) {
            return {};
        }
        m_file.seek(offset);
        return m_file.readBlock(count);
    }

    // The tags that hold pictures, and where those are, found by their headers alone.
    void find_tags() {
        find_id3v2(0);
        find_ape();
        find_riff_id3v2();
    }

    // A tag that reads as ID3v2 holds together or is read for its first `most_field` bytes only (parts_to_read cuts
    // what the walk leaves alone): the frames of an ID3v2 tag at `offset` that are above `most_field` and not text.
    // Left alone: a tag that is small, that is made safe as a whole or has an extended header (its frames do not lie
    // where the sizes say), and one whose frames the sizes do not lead from one to the next.
    void find_id3v2(TagLib::offset_t offset) {
        const TagLib::ByteVector header = bytes_at(offset, static_cast<std::size_t>(id3_header_bytes));
        const TagLib::ByteVector marker(id3_marker_text.data(), id3_marker_text.size());
        if (header.size() != id3_header_bytes || header.mid(0, id3_marker_text.size()) != marker) {
            return;
        }
        const int version = static_cast<unsigned char>(header[id3_version_offset]);
        const auto flags = static_cast<unsigned char>(header[id3_flags_offset]);
        const std::size_t body_bytes = syncsafe(header.mid(id3_size_offset, id3_size_bytes));
        const TagLib::offset_t begin = offset + id3_header_bytes;
        if (version < id3_oldest || version > id3_newest || (flags & (id3_unsynchronised | id3_has_extended_header)) != 0 ||
            body_bytes <= most_field || begin + static_cast<TagLib::offset_t>(body_bytes) > m_length) {
            return;
        }
        const TagLib::offset_t end = begin + static_cast<TagLib::offset_t>(body_bytes);
        const std::size_t header_bytes = version == id3_old_version ? id3_old_frame_header_bytes : id3_frame_header_bytes;
        const std::size_t id_bytes = version == id3_old_version ? id3_old_id_bytes : id3_id_bytes;
        const unsigned int size_bytes = version == id3_old_version ? id3_old_size_bytes : id3_size_bytes;
        // A frame's name is capital letters and digits.
        const auto name_at = [&](TagLib::offset_t at) {
            const TagLib::ByteVector name = bytes_at(at, id_bytes);
            return name.size() == id_bytes && std::ranges::all_of(name, [](char letter) {
                       return (letter >= 'A' && letter <= 'Z') || (letter >= '0' && letter <= '9');
                   });
        };
        // What follows a frame is the next one, padding or the tag's end. A read that fails here (a stick pulled while
        // its tags are read) comes back empty: no byte to look at, and no crash on it.
        const auto frame_follows = [&](TagLib::offset_t at) {
            if (at + static_cast<TagLib::offset_t>(header_bytes) > end) {
                return true;
            }
            const TagLib::ByteVector next = bytes_at(at, 1);
            return name_at(at) || (next.size() == 1 && next[0] == '\0');
        };
        WalkedTag tag{{begin, end}, {}};
        TagLib::offset_t at = begin;
        for (std::size_t frame = 0; frame < most_frames && at + static_cast<TagLib::offset_t>(header_bytes) <= end; ++frame) {
            const TagLib::ByteVector head = bytes_at(at, header_bytes);
            if (head.size() != header_bytes || head[0] == '\0') {
                break;
            }
            const TagLib::ByteVector size_field = head.mid(id_bytes, size_bytes);
            const TagLib::offset_t data = at + static_cast<TagLib::offset_t>(header_bytes);
            std::size_t size = version == id3_syncsafe_version ? syncsafe(size_field) : plain(size_field);
            // TagLib's rule for what some writers do to 2.4 (iTunes puts plain sizes there): a made-safe size above 127
            // that leads to no frame name is taken as a plain one when that leads to one.
            if (version == id3_syncsafe_version && size > id3_safe_size_limit && !name_at(data + static_cast<TagLib::offset_t>(size))) {
                const std::size_t as_plain = plain(size_field);
                if (name_at(data + static_cast<TagLib::offset_t>(as_plain))) {
                    size = as_plain;
                }
            }
            if (size == 0 || std::cmp_greater(size, end - data) || !frame_follows(data + static_cast<TagLib::offset_t>(size))) {
                return;
            }
            if (size > most_field && head[0] != 'T') {
                tag.big.push_back({data, data + static_cast<TagLib::offset_t>(size)});
            }
            at = data + static_cast<TagLib::offset_t>(size);
        }
        m_tags.push_back(std::move(tag));
    }

    // The APE tag at the file's end (also before an ID3v1 tag), its binary items above `most_field` (covers).
    void find_ape() {
        for (const TagLib::offset_t after : {TagLib::offset_t{0}, id3v1_bytes}) {
            const TagLib::offset_t footer = m_length - after - ape_footer_bytes;
            const TagLib::ByteVector marker(ape_marker_text.data(), ape_marker_text.size());
            const TagLib::ByteVector head = bytes_at(footer, static_cast<std::size_t>(ape_footer_bytes));
            if (head.size() != ape_footer_bytes || head.mid(0, ape_marker_text.size()) != marker) {
                continue;
            }
            const std::size_t tag_bytes = little(head.mid(ape_size_offset, ape_field_bytes));
            const std::size_t items = little(head.mid(ape_count_offset, ape_field_bytes));
            if (tag_bytes <= static_cast<std::size_t>(ape_footer_bytes) ||
                std::cmp_greater(tag_bytes, m_length)) {
                return;
            }
            const TagLib::offset_t begin = footer - static_cast<TagLib::offset_t>(tag_bytes - static_cast<std::size_t>(ape_footer_bytes));
            if (footer - begin <= static_cast<TagLib::offset_t>(most_field)) {
                return;
            }
            WalkedTag tag{{begin, footer}, {}};
            TagLib::offset_t at = begin;
            for (std::size_t item = 0; item < std::min(items, most_frames) && at + static_cast<TagLib::offset_t>(ape_item_header_bytes) <= footer; ++item) {
                const TagLib::ByteVector head_of_item = bytes_at(at, ape_item_header_bytes);
                const auto value_bytes = little(head_of_item.mid(0, ape_field_bytes));
                const auto kind = static_cast<std::uint32_t>(little(head_of_item.mid(ape_flags_offset, ape_field_bytes)));
                const TagLib::ByteVector key = bytes_at(at + static_cast<TagLib::offset_t>(ape_item_header_bytes),
                                                        std::min<std::size_t>(ape_longest_key_bytes + 1, static_cast<std::size_t>(footer - at)));
                const int key_end = key.find('\0');
                if (head_of_item.size() != ape_item_header_bytes || key_end < 0) {
                    return;
                }
                const TagLib::offset_t value = at + static_cast<TagLib::offset_t>(ape_item_header_bytes) + key_end + 1;
                if (std::cmp_greater(value_bytes, footer - value)) {
                    return;
                }
                if (value_bytes > most_field && (kind & ape_item_kind_mask) == ape_item_binary) {
                    tag.big.push_back({value, value + static_cast<TagLib::offset_t>(value_bytes)});
                }
                at = value + static_cast<TagLib::offset_t>(value_bytes);
            }
            m_tags.push_back(std::move(tag));
            return;
        }
    }

    // The ID3 chunk of a WAV or an AIFF file.
    void find_riff_id3v2() {
        const TagLib::ByteVector head = bytes_at(0, riff_header_bytes);
        if (head.size() != riff_header_bytes) {
            return;
        }
        const bool wav = head.mid(0, riff_form_bytes) == "RIFF" && head.mid(riff_form_bytes * 2, riff_form_bytes) == "WAVE";
        const bool aiff = head.mid(0, riff_form_bytes) == "FORM" &&
                          (head.mid(riff_form_bytes * 2, riff_form_bytes) == "AIFF" || head.mid(riff_form_bytes * 2, riff_form_bytes) == "AIFC");
        if (!wav && !aiff) {
            return;
        }
        TagLib::offset_t at = riff_header_bytes;
        for (std::size_t chunk = 0; chunk < most_frames && at + static_cast<TagLib::offset_t>(riff_chunk_header_bytes) <= m_length; ++chunk) {
            const TagLib::ByteVector chunk_head = bytes_at(at, riff_chunk_header_bytes);
            if (chunk_head.size() != riff_chunk_header_bytes) {
                return;
            }
            const TagLib::ByteVector name = chunk_head.mid(0, riff_form_bytes);
            const std::size_t size = wav ? little(chunk_head.mid(riff_form_bytes, riff_form_bytes)) : big_endian(chunk_head.mid(riff_form_bytes, riff_form_bytes));
            if (name == "ID3 " || name == "id3 ") {
                find_id3v2(at + static_cast<TagLib::offset_t>(riff_chunk_header_bytes));
                return;
            }
            at += static_cast<TagLib::offset_t>(riff_chunk_header_bytes + size);
            // Some writers leave the pad byte of an odd chunk out; TagLib takes it only where it is a zero.
            if ((size & 1U) != 0 && bytes_at(at, 1) == TagLib::ByteVector(1, '\0')) {
                ++at;
            }
        }
    }

    [[nodiscard]] static std::size_t big_endian(const TagLib::ByteVector& bytes) {
        std::size_t number = 0;
        for (const char byte : bytes) {
            number = (number << CHAR_BIT) | static_cast<unsigned char>(byte);
        }
        return number;
    }

    [[nodiscard]] static std::size_t plain(const TagLib::ByteVector& bytes) { return big_endian(bytes); }

    [[nodiscard]] static std::size_t little(const TagLib::ByteVector& bytes) {
        std::size_t number = 0;
        for (const char byte : bytes | std::views::reverse) {
            number = (number << CHAR_BIT) | static_cast<unsigned char>(byte);
        }
        return number;
    }

    // Seven bits a byte; 0 for a byte with the top bit set, which no size has.
    [[nodiscard]] static std::size_t syncsafe(const TagLib::ByteVector& bytes) {
        std::size_t number = 0;
        for (const char byte : bytes) {
            if ((static_cast<unsigned char>(byte) & ~id3_syncsafe_mask) != 0) {
                return 0;
            }
            number = (number << id3_syncsafe_bits) | static_cast<unsigned char>(byte);
        }
        return number;
    }

    std::string m_name;
    TagLib::FileStream m_file;
    TagLib::offset_t m_length;
    bool m_whole;
    std::size_t m_most_read;
    std::size_t m_most_given;
    std::size_t m_read_left;
    std::size_t m_given_left;
    std::vector<WalkedTag> m_tags;
    bool m_named = false;
};

QString to_qstring(const TagLib::String& text) {
    return QString::fromStdString(text.to8Bit(true)).trimmed();
}

// "3" or "3/12"; 0 when it is neither.
int number_of(const QString& text) {
    bool whole = false;
    const int number = text.section(u'/', 0, 0).trimmed().toInt(&whole);
    return whole && number > 0 && number <= most_number ? number : 0;
}

// Nothing for a length of zero or one no file has; whole seconds, from half a second on rounded up.
std::optional<std::chrono::seconds> length_of(std::int64_t milliseconds) {
    const std::int64_t seconds = (milliseconds + milliseconds_a_second / 2) / milliseconds_a_second;
    if (milliseconds <= 0 || seconds <= 0 || seconds > longest_seconds) {
        return std::nullopt;
    }
    return std::chrono::seconds(seconds);
}

template <typename Kind>
bool is_a(const TagLib::File* file) {
    return dynamic_cast<const Kind*>(file) != nullptr;
}

// MPEG audio by its first frame (layer I, rare, is none of the list's); by the ending (which TagLib read it by) when it
// has none but a tag, as an MP3 file cut after its tag. Without either it is no audio: TagLib takes any file named so
// for MPEG.
AudioFormat mpeg_format_of(const TagLib::MPEG::File& mpeg, const std::filesystem::path& path) {
    if (const TagLib::MPEG::Properties* sound = mpeg.audioProperties()) {
        if (sound->isADTS()) {
            return AudioFormat::aac;
        }
        switch (sound->layer()) {
        case mpeg_layer_1:
            return AudioFormat::unknown;
        case mpeg_layer_2:
            return AudioFormat::mp2;
        case mpeg_layer_3:
            return AudioFormat::mp3;
        default:
            break;
        }
    }
    if (!mpeg.hasID3v2Tag() && !mpeg.hasID3v1Tag() && !mpeg.hasAPETag()) {
        return AudioFormat::unknown;
    }
    return mpeg_format_of_ending(path);
}

// By the reader read_audio_tags opened (by the contents first, by the ending where they tell none or say MPEG under
// another ending), and for MPEG and MP4 by what their audio properties say.
AudioFormat format_of(const TagLib::FileRef& reader, const std::filesystem::path& path) {
    const TagLib::File* file = reader.file();
    if (const auto* mpeg = dynamic_cast<const TagLib::MPEG::File*>(file)) {
        return mpeg_format_of(*mpeg, path);
    }
    if (const auto* mp4 = dynamic_cast<const TagLib::MP4::File*>(file)) {
        const TagLib::MP4::Properties* sound = mp4->audioProperties();
        const TagLib::MP4::Properties::Codec codec = sound == nullptr ? TagLib::MP4::Properties::Unknown : sound->codec();
        return codec == TagLib::MP4::Properties::AAC    ? AudioFormat::aac
               : codec == TagLib::MP4::Properties::ALAC ? AudioFormat::alac
                                                        : AudioFormat::unknown;
    }
    if (is_a<TagLib::FLAC::File>(file) || is_a<TagLib::Ogg::FLAC::File>(file)) {
        return AudioFormat::flac;
    }
    if (is_a<TagLib::Ogg::Vorbis::File>(file)) {
        return AudioFormat::ogg_vorbis;
    }
    if (is_a<TagLib::Ogg::Opus::File>(file)) {
        return AudioFormat::opus;
    }
    if (is_a<TagLib::Ogg::Speex::File>(file)) {
        return AudioFormat::speex;
    }
    if (is_a<TagLib::ASF::File>(file)) {
        return AudioFormat::wma;
    }
    if (is_a<TagLib::RIFF::WAV::File>(file)) {
        return AudioFormat::wav;
    }
    if (is_a<TagLib::RIFF::AIFF::File>(file)) {
        return AudioFormat::aiff;
    }
    if (is_a<TagLib::APE::File>(file)) {
        return AudioFormat::ape;
    }
    if (is_a<TagLib::MPC::File>(file)) {
        return AudioFormat::musepack;
    }
    if (is_a<TagLib::WavPack::File>(file)) {
        return AudioFormat::wavpack;
    }
    return AudioFormat::unknown;
}

// The source's bit depth, by the properties of the lossless formats that tell one.
int bits_of(const TagLib::AudioProperties* properties) {
    if (const auto* flac = dynamic_cast<const TagLib::FLAC::Properties*>(properties)) {
        return flac->bitsPerSample();
    }
    if (const auto* wav = dynamic_cast<const TagLib::RIFF::WAV::Properties*>(properties)) {
        return wav->bitsPerSample();
    }
    if (const auto* aiff = dynamic_cast<const TagLib::RIFF::AIFF::Properties*>(properties)) {
        return aiff->bitsPerSample();
    }
    if (const auto* mp4 = dynamic_cast<const TagLib::MP4::Properties*>(properties)) {
        return mp4->codec() == TagLib::MP4::Properties::ALAC ? mp4->bitsPerSample() : 0;
    }
    if (const auto* ape = dynamic_cast<const TagLib::APE::Properties*>(properties)) {
        return ape->bitsPerSample();
    }
    if (const auto* wavpack = dynamic_cast<const TagLib::WavPack::Properties*>(properties)) {
        return wavpack->isLossless() ? wavpack->bitsPerSample() : 0;
    }
    if (const auto* asf = dynamic_cast<const TagLib::ASF::Properties*>(properties)) {
        return asf->codec() == TagLib::ASF::Properties::WMA9Lossless ? asf->bitsPerSample() : 0;
    }
    return 0;
}

// The format is told by the contents. Where they name none (an MP3 file cut after its tag has no frame), or MPEG for a
// file whose ending names another format (TagLib takes four frame headers of chance bytes for MP3), the ending is
// tried. The stream outlives the reader.
TagLib::FileRef open_by_format(LimitedStream& stream, const std::filesystem::path& file, bool with_sound) {
    const auto open = [&stream, with_sound](bool named) {
        stream.start_over(named);
        return TagLib::FileRef(&stream, with_sound, TagLib::AudioProperties::Fast);
    };
    TagLib::FileRef reader = open(false);
    const bool mpeg = dynamic_cast<const TagLib::MPEG::File*>(reader.file()) != nullptr;
    if (reader.isNull() || (mpeg && mpeg_format_of_ending(file) == AudioFormat::unknown)) {
        if (const TagLib::FileRef named = open(true); !named.isNull()) {
            reader = named;
        }
    }
    return reader;
}

AudioTags tags_of(const TagLib::FileRef& file, const std::filesystem::path& path) {
    AudioTags tags;
    tags.format = format_of(file, path);
    tags.in_ogg = is_a<TagLib::Ogg::File>(file.file());
    tags.in_mp4 = is_a<TagLib::MP4::File>(file.file());
    const TagLib::Tag* tag = file.tag();
    if (tag != nullptr) {
        tags.title = to_qstring(tag->title());
    }
    // The numbers from the text, so that "3x" is none (a tag's own reading of it takes the digits it starts with); a
    // track that only an ID3v1 tag behind an ID3v2 one holds is not among the properties, and is the tag's.
    const TagLib::PropertyMap properties = file.properties();
    const auto text_of = [&properties](const char* key) -> std::optional<QString> {
        const auto found = properties.find(key);
        if (found == properties.end() || found->second.isEmpty()) {
            return std::nullopt;
        }
        return to_qstring(found->second.front());
    };
    if (const auto track = text_of(track_property)) {
        tags.track = number_of(*track);
    } else if (tag != nullptr) {
        tags.track = number_of(QString::number(tag->track()));
    }
    if (const auto disc = text_of(disc_property)) {
        tags.disc = number_of(*disc);
    }
    if (const TagLib::AudioProperties* sound = file.audioProperties()) {
        tags.length = length_of(sound->lengthInMilliseconds());
        tags.sample_rate = std::max(sound->sampleRate(), 0);
        tags.bits = bits_of(sound);
        tags.channels = std::max(sound->channels(), 0);
    }
    return tags;
}

// Goes through the sound of a file from its start to its end, past the tags, to tell how long it lasts.
class SoundReader : public TagLib::File {
public:
    SoundReader(TagLib::IOStream* stream, std::stop_token stop) : File(stream), m_stop(std::move(stop)), m_length(length()) {}

    // Nothing here has a use for these.
    [[nodiscard]] TagLib::Tag* tag() const override { return nullptr; }
    [[nodiscard]] TagLib::AudioProperties* audioProperties() const override { return nullptr; }
    bool save() override { return false; }

    // Nothing for a file without sound, or after a stop.
    [[nodiscard]] std::optional<std::chrono::milliseconds> sound_length() {
        const TagLib::offset_t whole = m_length;
        leave_out_end_tags();
        std::optional<std::chrono::milliseconds> found = walked_length();
        if (!found && m_length < whole) {
            // What looked like a tag's end claimed the sound too.
            m_length = whole;
            found = walked_length();
        }
        return found;
    }

protected:
    // The most zeros beside a song that are taken for padding: 4 s at 128 kbit/s, less than a song.
    static constexpr TagLib::offset_t most_padding_bytes = 64 << 10;

    [[nodiscard]] bool stopped() const { return m_stop.stop_requested(); }
    // Of what is walked: without the tags at the end, once they are left out.
    [[nodiscard]] TagLib::offset_t end() const { return m_length; }

    [[nodiscard]] static TagLib::ByteVector bytes_of(std::string_view text) {
        return {text.data(), static_cast<unsigned int>(text.size())};
    }

    // False for more of them than padding has.
    [[nodiscard]] bool holds_only_zeros(TagLib::offset_t from, TagLib::offset_t to) {
        if (to - from > most_padding_bytes) {
            return false;
        }
        seek(from);
        const TagLib::ByteVector bytes = readBlock(static_cast<std::size_t>(to - from));
        return std::ranges::all_of(bytes, [](char byte) { return byte == 0; });
    }

    // The size of the tag that starts at `at`; 0 for none.
    [[nodiscard]] TagLib::offset_t tag_bytes(TagLib::offset_t at) {
        seek(at);
        const TagLib::ByteVector head = readBlock(static_cast<std::size_t>(ape_footer_bytes));
        const auto starts_with = [&head](std::string_view marker) { return head.startsWith(bytes_of(marker)); };
        if (starts_with(id3_marker_text) && head.size() >= id3_header_bytes) {
            return TagLib::ID3v2::Header(head.mid(0, static_cast<unsigned int>(id3_header_bytes))).completeTagSize();
        }
        if (starts_with(ape_marker_text)) {
            return TagLib::APE::Footer(head).completeTagSize();
        }
        return starts_with(id3v1_marker_text) ? id3v1_bytes : 0;
    }

private:
    // From the start to end().
    [[nodiscard]] virtual std::optional<std::chrono::milliseconds> walked_length() = 0;

    // Tags at the file's end that only their own ends tell: ID3v1, APE without a header and Lyrics3.
    void leave_out_end_tags() {
        while (true) {
            const TagLib::offset_t tag = end_tag_bytes();
            if (tag <= 0 || tag > m_length) {
                return;
            }
            m_length -= tag;
        }
    }

    [[nodiscard]] TagLib::ByteVector last_bytes(TagLib::offset_t count) {
        const TagLib::offset_t from = std::max(m_length - count, TagLib::offset_t{0});
        seek(from);
        return readBlock(static_cast<std::size_t>(m_length - from));
    }

    [[nodiscard]] TagLib::offset_t end_tag_bytes() {
        const TagLib::ByteVector id3 = last_bytes(id3v1_bytes);
        if (id3.size() == id3v1_bytes && id3.startsWith(bytes_of(id3v1_marker_text))) {
            return id3v1_bytes;
        }
        const TagLib::ByteVector ape = last_bytes(ape_footer_bytes);
        if (ape.size() == ape_footer_bytes && ape.startsWith(bytes_of(ape_marker_text))) {
            return TagLib::APE::Footer(ape).completeTagSize();
        }
        // TagLib's endsWith reads outside of bytes that are fewer than the text.
        const auto ends_with = [&](std::string_view text) { return ape.size() >= text.size() && ape.endsWith(bytes_of(text)); };
        const auto end_bytes = static_cast<unsigned int>(lyrics_2_end_text.size() + lyrics_size_digits);
        if (ape.size() >= end_bytes && ends_with(lyrics_2_end_text)) {
            bool read = false;
            const int size = TagLib::String(ape.mid(ape.size() - end_bytes, lyrics_size_digits)).toInt(&read);
            return read && size > 0 ? TagLib::offset_t{size} + end_bytes : 0;
        }
        if (ends_with(lyrics_1_end_text)) {
            const TagLib::ByteVector lyrics = last_bytes(most_lyrics_1_bytes);
            const int start = lyrics.rfind(bytes_of(lyrics_start_text));
            return start < 0 ? 0 : static_cast<TagLib::offset_t>(lyrics.size()) - start;
        }
        return 0;
    }

    std::stop_token m_stop;
    // Asking the stream for it moves the file's place.
    TagLib::offset_t m_length;
};

// The frames of MPEG audio one after another, and the tags between them.
class FrameReader final : public SoundReader {
public:
    using SoundReader::SoundReader;

private:
    // Nothing for AAC in LATM, where only chance makes something look like a frame.
    [[nodiscard]] std::optional<std::chrono::milliseconds> walked_length() override {
        if (is_latm()) {
            return std::nullopt;
        }
        double milliseconds = 0;
        TagLib::offset_t framed = 0;
        TagLib::offset_t lost = 0;
        // Behind a song that has all its frames: padding at the file's end, but lost sound where another song follows.
        TagLib::offset_t behind_a_complete_song = 0;
        bool behind_a_tag = false;
        FirstSong first;
        // How many frames of sound are still to come by the song's Xing header.
        std::optional<unsigned int> to_come;
        for (TagLib::offset_t at = 0; at < end();) {
            if (stopped()) {
                return std::nullopt;
            }
            const TagLib::MPEG::Header frame(this, at, false);
            if (is_whole(frame)) {
                lost += std::exchange(behind_a_complete_song, 0);
                // A song starts at the file's start and behind a tag, also in the middle of songs joined end to end, and
                // may start where the one before is complete.
                const bool may_start = !first.begun || behind_a_tag || to_come == 0;
                const std::optional<unsigned int> stated = may_start ? stated_frames(at, frame.frameLength()) : std::nullopt;
                if (may_start) {
                    to_come = stated;
                }
                first.ended = first.ended || (first.begun && stated);
                if (!first.begun) {
                    first.begun = true;
                    first.stated = stated;
                }
                // The frame with the Xing header holds no sound; another one behind a tag can lack the bits of the one
                // before it that it leans on.
                if (!stated && !behind_a_tag) {
                    milliseconds += static_cast<double>(milliseconds_a_second) * frame.samplesPerFrame() / frame.sampleRate();
                    framed += frame.frameLength();
                    first.found += first.ended ? 0U : 1U;
                    if (to_come && *to_come > 0) {
                        --*to_come;
                    }
                }
                behind_a_tag = false;
                at += frame.frameLength();
            } else if (const TagLib::offset_t tag = tag_bytes(at); tag > 0) {
                // Another song is to follow, of which nothing is known yet.
                behind_a_tag = true;
                first.ended = first.begun;
                to_come.reset();
                at += tag;
            } else {
                const TagLib::offset_t next = next_frame(at + 1);
                const bool complete = to_come && *to_come <= uncounted_frames;
                const bool may_be_padding = !first.begun && holds_only_zeros(at, next);
                (may_be_padding ? first.zeros_before : complete ? behind_a_complete_song : lost) += next - at;
                at = next;
            }
        }
        if (stopped() || framed == 0) {
            return std::nullopt;
        }
        lost += first.has_only_padding_before() ? 0 : first.zeros_before;
        const double with_lost = milliseconds * (1 + static_cast<double>(lost) / static_cast<double>(framed));
        return std::chrono::milliseconds(std::llround(with_lost));
    }

    // Some encoders count the frame of the Xing header too, which holds no sound.
    static constexpr unsigned int uncounted_frames = 1;

    // The first song with a frame left. Zeros before that frame are padding when the song has exactly the frames that its Xing
    // header states; else its start may have been there. Many zeros, or anything else, may have been a whole song before it.
    struct FirstSong {
        bool begun = false;
        // Another song or a tag came.
        bool ended = false;
        TagLib::offset_t zeros_before = 0;
        std::optional<unsigned int> stated;
        unsigned int found = 0;

        [[nodiscard]] bool has_only_padding_before() const {
            return zeros_before <= most_padding_bytes && stated && found > 0 &&
                   (found == *stated || found + uncounted_frames == *stated);
        }
    };

    [[nodiscard]] static bool is_whole(const TagLib::MPEG::Header& frame) {
        return frame.isValid() && frame.frameLength() > mpeg_header_bytes && frame.sampleRate() > 0;
    }

    [[nodiscard]] bool is_latm() {
        seek(0);
        const TagLib::ByteVector head = readBlock(2);
        return head.size() == 2 && static_cast<unsigned char>(head[0]) == latm_sync_first &&
               (static_cast<unsigned char>(head[1]) & latm_sync_second) == latm_sync_second;
    }

    // What the Xing header in the frame at `at` states; nothing for a frame of sound.
    [[nodiscard]] std::optional<unsigned int> stated_frames(TagLib::offset_t at, int frame_bytes) {
        seek(at);
        const TagLib::MPEG::XingHeader stated(readBlock(static_cast<std::size_t>(frame_bytes)));
        return stated.isValid() ? std::optional(stated.totalFrames()) : std::nullopt;
    }

    // The first frame from `from` on that another one follows; the file's end for none, or after a stop.
    [[nodiscard]] TagLib::offset_t next_frame(TagLib::offset_t from) {
        for (TagLib::offset_t begin = from; begin < end() && !stopped(); begin += static_cast<TagLib::offset_t>(search_bytes)) {
            seek(begin);
            // One more, for a start that lies on the edge.
            const TagLib::ByteVector bytes = readBlock(search_bytes + 1);
            const int last = static_cast<int>(bytes.size()) - 1;
            for (int index = 0; index < last; ++index) {
                const auto first = static_cast<unsigned char>(bytes[index]);
                const auto second = static_cast<unsigned char>(bytes[index + 1]);
                if (first == mpeg_sync_first && second != mpeg_sync_first && (second & mpeg_sync_second) == mpeg_sync_second &&
                    is_whole(TagLib::MPEG::Header(this, begin + index, true))) {
                    return begin + index;
                }
            }
        }
        return end();
    }
};

consteval std::array<std::uint32_t, byte_values> checksums_of_a_byte() {
    std::array<std::uint32_t, byte_values> table{};
    for (std::size_t value = 0; value < table.size(); ++value) {
        std::uint32_t sum = static_cast<std::uint32_t>(value) << top_byte_shift;
        for (int bit = 0; bit < CHAR_BIT; ++bit) {
            sum = (sum & top_bit) != 0 ? (sum << 1U) ^ ogg_checksum_polynomial : sum << 1U;
        }
        table.at(value) = sum;
    }
    return table;
}

std::uint32_t ogg_checksum(const TagLib::ByteVector& bytes) {
    static constexpr std::array<std::uint32_t, byte_values> ogg_checksums = checksums_of_a_byte();
    std::uint32_t sum = 0;
    for (const char byte : bytes) {
        sum = (sum << static_cast<unsigned int>(CHAR_BIT)) ^
              ogg_checksums.at((sum >> top_byte_shift) ^ static_cast<unsigned char>(byte));
    }
    return sum;
}

// How long an Opus packet lasts, in samples at opus_rate (RFC 6716, section 3.1): its first byte tells the length of its
// frames and how many there are, or that the second one tells that.
std::int64_t opus_samples(const TagLib::ByteVector& packet) {
    if (packet.isEmpty()) {
        return 0;
    }
    constexpr std::array<int, 4> speech_frames{480, 960, 1920, 2880};
    constexpr std::array<int, 4> music_frames{120, 240, 480, 960};
    constexpr unsigned int kind_shift = 3;
    constexpr unsigned int first_mixed_kind = 12;
    constexpr unsigned int first_music_kind = 16;
    constexpr unsigned int count_mask = 0x3;
    constexpr unsigned int told_count_mask = 0x3f;
    const auto first = static_cast<unsigned char>(packet[0]);
    const unsigned int kind = first >> kind_shift;
    const int frame = kind >= first_music_kind   ? music_frames.at(kind & count_mask)
                      : kind >= first_mixed_kind ? speech_frames.at(kind & 1U)
                                                 : speech_frames.at(kind & count_mask);
    const unsigned int count = first & count_mask;
    if (count == count_mask) {
        return packet.size() > 1 ? std::int64_t{frame} * (static_cast<unsigned char>(packet[1]) & told_count_mask) : 0;
    }
    return std::int64_t{frame} * (count == 0 ? 1 : 2);
}

// The pages of an Ogg file one after another. Songs joined end to end to one file each have a clock of their own, and so does
// a song cut out of a running stream, whose clock does not start at zero; TagLib tells the last page's time alone. Every page
// has a checksum, so what is damaged is known, and ffmpeg passes over it as well.
class OggReader final : public SoundReader {
public:
    using SoundReader::SoundReader;

private:
    struct Page {
        unsigned char flags = 0;
        std::int64_t clock = ogg_no_clock;
        unsigned int stream = 0;
        TagLib::ByteVector pieces;
        TagLib::ByteVector body;
        TagLib::offset_t bytes = 0;
    };

    // `cut`: the file ends before the page does.
    enum class Found : std::uint8_t { whole, cut, none };

    enum class Codec : std::uint8_t { vorbis, opus, other };

    // The stream of a song's sound, as its first page tells it.
    struct Sound {
        unsigned int stream = 0;
        Codec codec = Codec::other;
        // Of the clock.
        int rate = 0;
        // What a packet holds; for Vorbis the most it can. Opus packets tell it each.
        std::int64_t packet_samples = 0;
        // At the start, not played.
        std::int64_t skipped_samples = 0;
        double samples = 0;
        std::optional<std::int64_t> clock;
        bool ended = false;
    };

    // Nothing when the sound of one of its songs is of a codec that is not known here.
    [[nodiscard]] std::optional<std::chrono::milliseconds> walked_length() override {
        start_over();
        for (TagLib::offset_t at = 0; at < end();) {
            if (stopped()) {
                return std::nullopt;
            }
            Page page;
            const Found found = read_page(at, page);
            if (found == Found::whole) {
                take(page);
                at += page.bytes;
                continue;
            }
            // The next first page is then another song's, also where nothing else of the one before is left.
            m_among_first_pages = false;
            if (const TagLib::offset_t tag = tag_bytes(at); tag > 0 && is_a_place_between(at + tag)) {
                at += tag;
                continue;
            }
            const TagLib::offset_t next = next_page(at + 1);
            const bool padding = m_sound && m_sound->ended && holds_only_zeros(at, next);
            // At the end of a file that was cut lies a part of a page, which no player plays.
            if (next < end() || (found != Found::cut && !padding)) {
                m_lost += next - at;
            }
            at = next;
        }
        end_song();
        if (stopped() || m_untold || m_sound_bytes == 0 || m_milliseconds <= 0) {
            return std::nullopt;
        }
        const double with_lost = m_milliseconds * (1 + static_cast<double>(m_lost) / static_cast<double>(m_sound_bytes));
        return std::chrono::milliseconds(std::llround(std::min(with_lost, static_cast<double>(longest_seconds * milliseconds_a_second))));
    }

    void start_over() {
        m_streams.clear();
        m_sound.reset();
        m_among_first_pages = false;
        m_untold = false;
        m_milliseconds = 0;
        m_sound_bytes = 0;
        m_waiting_bytes = 0;
        m_lost = 0;
    }

    [[nodiscard]] Found read_page(TagLib::offset_t at, Page& page) {
        seek(at);
        const TagLib::ByteVector marker = bytes_of(ogg_marker_text);
        TagLib::ByteVector head = readBlock(static_cast<std::size_t>(std::min<TagLib::offset_t>(ogg_header_bytes, end() - at)));
        if (head.size() < ogg_header_bytes) {
            return !head.isEmpty() && marker.startsWith(head.mid(0, marker.size())) ? Found::cut : Found::none;
        }
        if (!head.startsWith(marker) || head[ogg_version_at] != 0) {
            return Found::none;
        }
        page.pieces = readBlock(static_cast<unsigned char>(head[ogg_pieces_at]));
        const auto body_bytes = std::transform_reduce(page.pieces.begin(), page.pieces.end(), std::size_t{0}, std::plus<>(),
                                                      [](char piece) { return std::size_t{static_cast<unsigned char>(piece)}; });
        page.bytes = static_cast<TagLib::offset_t>(ogg_header_bytes + static_cast<unsigned char>(head[ogg_pieces_at]) + body_bytes);
        if (at + page.bytes > end()) {
            return Found::cut;
        }
        page.body = readBlock(body_bytes);
        const unsigned int stated = head.toUInt(ogg_checksum_at, false);
        std::fill_n(head.begin() + ogg_checksum_at, sizeof(stated), '\0');
        if (ogg_checksum(head + page.pieces + page.body) != stated) {
            return Found::none;
        }
        page.flags = static_cast<unsigned char>(head[ogg_flags_at]);
        page.clock = head.toLongLong(ogg_clock_at, false);
        page.stream = head.toUInt(ogg_stream_at, false);
        return Found::whole;
    }

    // The first whole page from `from` on; the file's end for none, or after a stop.
    [[nodiscard]] TagLib::offset_t next_page(TagLib::offset_t from) {
        const TagLib::ByteVector marker = bytes_of(ogg_marker_text);
        for (TagLib::offset_t begin = from; begin < end() && !stopped(); begin += static_cast<TagLib::offset_t>(search_bytes)) {
            seek(begin);
            // More, for a marker that lies on the edge.
            const TagLib::ByteVector bytes = readBlock(search_bytes + marker.size() - 1);
            for (int index = bytes.find(marker); index >= 0 && !stopped(); index = bytes.find(marker, static_cast<unsigned int>(index) + 1)) {
                Page page;
                if (read_page(begin + index, page) == Found::whole) {
                    return begin + index;
                }
            }
        }
        return end();
    }

    [[nodiscard]] bool is_a_place_between(TagLib::offset_t at) {
        Page page;
        return at == end() || (at < end() && read_page(at, page) == Found::whole);
    }

    void take(const Page& page) {
        if ((page.flags & ogg_first_of_a_stream) != 0) {
            // The first pages of a song's streams stand together; ffmpeg plays the first one of sound.
            if (!m_among_first_pages) {
                end_song();
            }
            m_among_first_pages = true;
            m_streams.push_back(page.stream);
            if (!m_sound) {
                m_sound = sound_of(page);
            }
            return;
        }
        m_among_first_pages = false;
        if (!std::ranges::contains(m_streams, page.stream)) {
            // Of a song whose first page is gone: nobody can play it.
            m_lost += page.bytes;
        } else if (m_sound && m_sound->stream == page.stream) {
            take_sound(*m_sound, page);
        }
    }

    void end_song() {
        if (m_sound) {
            const double played = m_sound->samples - static_cast<double>(m_sound->skipped_samples);
            m_milliseconds += std::max(played, 0.0) * milliseconds_a_second / m_sound->rate;
        }
        m_untold = m_untold || (!m_streams.empty() && !m_sound);
        m_streams.clear();
        m_sound.reset();
        m_waiting_bytes = 0;
    }

    void take_sound(Sound& sound, const Page& page) {
        sound.ended = (page.flags & ogg_last_of_a_stream) != 0;
        m_waiting_bytes += page.bytes;
        if (page.clock < 0) {
            return;
        }
        if (page.clock == 0) {
            // The tags and what else comes before the sound.
            m_waiting_bytes = 0;
            sound.clock.reset();
            return;
        }
        m_sound_bytes += std::exchange(m_waiting_bytes, 0);
        if (sound.clock && page.clock >= *sound.clock) {
            sound.samples += static_cast<double>(page.clock - *sound.clock);
        } else {
            // The first page of sound, or of another song whose first page is gone. Its clock tells its end: later than it can
            // last, it did not start at zero. Of Vorbis only the most is known, so such a page is left out.
            const std::int64_t most = samples_in(page, sound);
            sound.samples += static_cast<double>(page.clock <= most ? page.clock : sound.codec == Codec::vorbis ? 0 : most);
        }
        sound.clock = page.clock;
    }

    // Of the packets that end on the page; one that came over from the page before is left out.
    [[nodiscard]] static std::int64_t samples_in(const Page& page, const Sound& sound) {
        std::int64_t samples = 0;
        bool came_over = (page.flags & ogg_continues_a_packet) != 0;
        unsigned int from = 0;
        unsigned int to = 0;
        for (const char piece : page.pieces) {
            to += static_cast<unsigned char>(piece);
            if (static_cast<unsigned char>(piece) == ogg_full_piece) {
                continue;
            }
            if (!std::exchange(came_over, false)) {
                samples += sound.codec == Codec::opus ? opus_samples(page.body.mid(from, to - from)) : sound.packet_samples;
            }
            from = to;
        }
        return samples;
    }

    // Nothing for a stream of no sound, or of another codec.
    [[nodiscard]] static std::optional<Sound> sound_of(const Page& page) {
        const TagLib::ByteVector& head = page.body;
        const auto starts_with = [&head](std::string_view marker) { return head.startsWith(bytes_of(marker)); };
        Sound sound{.stream = page.stream};
        if (starts_with(vorbis_marker_text) && head.size() > vorbis_blocks_at) {
            sound.codec = Codec::vorbis;
            sound.rate = static_cast<int>(head.toUInt(vorbis_rate_at, false));
            // Two blocks that follow each other give half of each.
            sound.packet_samples = (std::int64_t{1} << (static_cast<unsigned char>(head[vorbis_blocks_at]) >> vorbis_long_block_shift)) / 2;
        } else if (starts_with(opus_marker_text) && head.size() > opus_skipped_at + 1) {
            sound.codec = Codec::opus;
            sound.rate = opus_rate;
            sound.skipped_samples = head.toUShort(opus_skipped_at, false);
        } else if (starts_with(speex_marker_text) && head.size() >= speex_header_bytes) {
            sound.rate = static_cast<int>(head.toUInt(speex_rate_at, false));
            const std::int64_t samples = std::int64_t{head.toUInt(speex_frame_at, false)} * head.toUInt(speex_frames_at, false);
            sound.packet_samples = std::clamp<std::int64_t>(samples, 0, most_speex_samples);
        } else if (starts_with(ogg_flac_marker_text) && head.size() >= flac_rate_at + flac_rate_bytes) {
            sound.rate = static_cast<int>(head.toUInt(flac_rate_at, flac_rate_bytes) >> flac_rate_shift);
            sound.packet_samples = head.toUShort(flac_most_samples_at);
        }
        return sound.rate > 0 ? std::optional(sound) : std::nullopt;
    }

    // Of the song that is walked: all its streams, and that of its sound.
    std::vector<unsigned int> m_streams;
    std::optional<Sound> m_sound;
    bool m_among_first_pages = false;
    // Of all songs.
    bool m_untold = false;
    double m_milliseconds = 0;
    TagLib::offset_t m_sound_bytes = 0;
    // Of pages on which no packet ends: whether they are sound tells a later one.
    TagLib::offset_t m_waiting_bytes = 0;
    TagLib::offset_t m_lost = 0;
};


// How long an MP4 file plays by its header, which an editor that cuts without encoding anew shortens, where its tracks
// keep the length of all their sound.
std::optional<std::chrono::milliseconds> movie_length(TagLib::File& file) {
    const TagLib::MP4::Atoms atoms(&file);
    const TagLib::MP4::Atom* const header = atoms.find("moov", "mvhd");
    if (header == nullptr) {
        return std::nullopt;
    }
    file.seek(header->offset());
    const TagLib::ByteVector bytes = file.readBlock(static_cast<std::size_t>(std::min(header->length(), movie_header_bytes)));
    const bool long_numbers = bytes.size() > movie_version_at && bytes[movie_version_at] == 1;
    const unsigned int ticks_at = long_numbers ? movie_ticks_at_1 : movie_ticks_at;
    const unsigned int length_at = ticks_at + movie_ticks_bytes;
    const unsigned int length_bytes = long_numbers ? sizeof(std::int64_t) : sizeof(std::uint32_t);
    if (bytes.size() < length_at + length_bytes) {
        return std::nullopt;
    }
    const std::int64_t ticks = bytes.toUInt(ticks_at);
    const std::int64_t length = long_numbers ? bytes.toLongLong(length_at) : std::int64_t{bytes.toUInt(length_at)};
    if (ticks == 0 || length <= 0) {
        return std::nullopt;
    }
    return std::chrono::milliseconds(std::llround(static_cast<double>(length) * milliseconds_a_second / static_cast<double>(ticks)));
}

void silence_taglib() {
    static NoMessages no_messages;
    static const bool silenced = (TagLib::setDebugListener(&no_messages), true);
    static_cast<void>(silenced);
}

} // namespace

QString audio_format_name(AudioFormat format) {
    switch (format) {
    case AudioFormat::mp3:
        return QStringLiteral("MP3");
    case AudioFormat::mp2:
        return QStringLiteral("MP2");
    case AudioFormat::aac:
        return QStringLiteral("AAC");
    case AudioFormat::alac:
        return QStringLiteral("ALAC");
    case AudioFormat::flac:
        return QStringLiteral("FLAC");
    case AudioFormat::ogg_vorbis:
        return QStringLiteral("Ogg Vorbis");
    case AudioFormat::opus:
        return QStringLiteral("Opus");
    case AudioFormat::speex:
        return QStringLiteral("Speex");
    case AudioFormat::wma:
        return QStringLiteral("WMA");
    case AudioFormat::wav:
        return QStringLiteral("WAV");
    case AudioFormat::aiff:
        return QStringLiteral("AIFF");
    case AudioFormat::ape:
        return QStringLiteral("APE");
    case AudioFormat::musepack:
        return QStringLiteral("Musepack");
    case AudioFormat::wavpack:
        return QStringLiteral("WavPack");
    case AudioFormat::unknown:
        break;
    }
    return {};
}

bool is_audio_name(const QString& name) {
    return audio_ending_of(name) != nullptr;
}

AudioFormat format_of_ending(const QString& name) {
    const auto* const known = audio_ending_of(name);
    return known == nullptr ? AudioFormat::unknown : known->second;
}

std::optional<AudioTags> read_audio_tags(const std::filesystem::path& file) {
    silence_taglib();
    try {
        // A device or a pipe would block or never end.
        if (!std::filesystem::is_regular_file(file)) {
            return std::nullopt;
        }
        // The stream outlives the reader that uses it.
        LimitedStream stream(file);
        if (!stream.opened()) {
            return std::nullopt;
        }
        const TagLib::FileRef reader = open_by_format(stream, file, true);
        if (reader.isNull()) {
            return std::nullopt;
        }
        return tags_of(reader, file);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<std::chrono::milliseconds> read_sound_length(const std::filesystem::path& file, const std::stop_token& stop) {
    silence_taglib();
    try {
        if (!std::filesystem::is_regular_file(file)) {
            return std::nullopt;
        }
        LimitedStream stream(file);
        if (!stream.opened()) {
            return std::nullopt;
        }
        const TagLib::FileRef reader = open_by_format(stream, file, true);
        if (dynamic_cast<const TagLib::MPEG::File*>(reader.file()) != nullptr) {
            // Its frames lie all over the file, beyond the limits of a tag's reading; a few bytes of each are held at once.
            TagLib::FileStream whole(file.c_str(), true);
            return FrameReader(&whole, stop).sound_length();
        }
        if (is_a<TagLib::Ogg::File>(reader.file())) {
            TagLib::FileStream whole(file.c_str(), true);
            return OggReader(&whole, stop).sound_length();
        }
        const TagLib::AudioProperties* sound = reader.isNull() ? nullptr : reader.audioProperties();
        if (sound == nullptr || sound->lengthInMilliseconds() <= 0) {
            return std::nullopt;
        }
        const std::chrono::milliseconds stated(sound->lengthInMilliseconds());
        if (dynamic_cast<const TagLib::MP4::File*>(reader.file()) != nullptr) {
            return std::min(stated, movie_length(*reader.file()).value_or(stated));
        }
        return stated;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

namespace {

// Whether a picture of TagLib's complex properties fits one FLAC picture block.
bool fits_a_flac_block(const TagLib::VariantMap& picture) {
    const std::size_t bytes = flac_picture_fields_bytes + picture.value("mimeType").toString().data(TagLib::String::UTF8).size() +
                              picture.value("description").toString().data(TagLib::String::UTF8).size() +
                              picture.value("data").toByteVector().size();
    return bytes <= flac_block_most_bytes;
}

// An MP3 gets an ID3v2.3 tag, which old players read, and no other.
bool save_copy(TagLib::FileRef& copy) {
    auto* const mpeg = dynamic_cast<TagLib::MPEG::File*>(copy.file());
    return mpeg != nullptr ? mpeg->save(TagLib::MPEG::File::ID3v2, TagLib::File::StripOthers, TagLib::ID3v2::v3) : copy.save();
}

// `copied` as far as TagLib noticed.
Copied save_pictures(const std::filesystem::path& output, TagLib::List<TagLib::VariantMap> pictures) {
    TagLib::FileRef to(output.c_str(), false);
    if (to.isNull()) {
        return Copied::failed;
    }
    if (dynamic_cast<TagLib::FLAC::File*>(to.file()) != nullptr) {
        TagLib::List<TagLib::VariantMap> fitting;
        for (const auto& picture : std::as_const(pictures)) {
            if (fits_a_flac_block(picture)) {
                fitting.append(picture);
            }
        }
        pictures = fitting;
        if (pictures.isEmpty()) {
            return Copied::none;
        }
    }
    if (!to.setComplexProperties("PICTURE", pictures)) {
        return Copied::failed;
    }
    return save_copy(to) ? Copied::copied : Copied::failed;
}

// Of `output`, just written, read anew: a tag at its end that was cut short, as on a full disk, holds none.
bool holds_pictures(const std::filesystem::path& output) {
    const TagLib::FileRef written(output.c_str(), false);
    return !written.isNull() && !written.complexProperties("PICTURE").isEmpty();
}

// Every format a conversion writes keeps such a value: an ID3v2.3 tag no date without a year, MP4 no track 0.
bool can_be_carried(std::string_view key, const TagLib::String& value) {
    const QString text = to_qstring(value);
    // A text above most_field is handed out as zeros.
    if (text.isEmpty() || text.contains(QChar::Null)) {
        return false;
    }
    if (key == track_property || key == disc_property) {
        return number_of(text) > 0;
    }
    return key != date_property || text.first(std::min(text.size(), year_digits)).toInt() >= first_full_year;
}

// Of `source`, those of carried_properties that it has a sound value for: from the tag its reader takes first, else, as
// the list reads them, from another tag of the file.
TagLib::PropertyMap carried_tags(const std::filesystem::path& source) {
    TagLib::PropertyMap carried;
    if (!std::filesystem::is_regular_file(source)) {
        return carried;
    }
    LimitedStream stream(source);
    if (!stream.opened()) {
        return carried;
    }
    const TagLib::FileRef from = open_by_format(stream, source, false);
    if (from.isNull()) {
        return carried;
    }
    TagLib::PropertyMap found = from.properties();
    if (const TagLib::Tag* tag = from.tag()) {
        const auto add = [&found](const char* key, const TagLib::String& value) {
            if (found.value(key).isEmpty()) {
                found.replace(key, value);
            }
        };
        add(title_property, tag->title());
        add(artist_property, tag->artist());
        add(album_property, tag->album());
        add(genre_property, tag->genre());
        add(date_property, TagLib::String::number(static_cast<int>(tag->year())));
        add(track_property, TagLib::String::number(static_cast<int>(tag->track())));
    }
    for (const char* const key : carried_properties) {
        TagLib::StringList values;
        for (const TagLib::String& value : found.value(key)) {
            if (can_be_carried(key, value)) {
                values.append(value);
            }
        }
        if (!values.isEmpty()) {
            carried.insert(key, values);
        }
    }
    return carried;
}

bool lacks(const TagLib::PropertyMap& tags, const TagLib::String& key) {
    return tags.value(key).toString().isEmpty();
}

// What was added; empty when nothing was, and nothing at all for a save that failed as far as TagLib noticed.
std::optional<TagLib::StringList> save_missing_tags(const std::filesystem::path& output, const TagLib::PropertyMap& carried) {
    TagLib::FileRef to(output.c_str(), false);
    if (to.isNull()) {
        return std::nullopt;
    }
    const TagLib::PropertyMap before = to.properties();
    TagLib::PropertyMap tags = before;
    for (const auto& [key, values] : carried) {
        if (lacks(before, key)) {
            tags.replace(key, values);
        }
    }
    to.setProperties(tags);
    // Not every value has a place in every format: an ID3v2 genre that is a number is none but for those of ID3v1's list.
    const TagLib::PropertyMap after = to.properties();
    TagLib::StringList added;
    for (const auto& [key, values] : carried) {
        if (lacks(before, key) && !lacks(after, key)) {
            added.append(key);
        }
    }
    return added.isEmpty() || save_copy(to) ? std::optional(added) : std::nullopt;
}

// Of `output` read anew, as holds_pictures.
bool holds_tags(const std::filesystem::path& output, const TagLib::StringList& keys) {
    const TagLib::FileRef written(output.c_str(), false);
    if (written.isNull()) {
        return false;
    }
    const TagLib::PropertyMap tags = written.properties();
    return std::ranges::none_of(keys, [&tags](const TagLib::String& key) { return lacks(tags, key); });
}

} // namespace

Copied copy_pictures(const std::filesystem::path& source, const std::filesystem::path& output) {
    TagLib::List<TagLib::VariantMap> pictures;
    try {
        if (!std::filesystem::is_regular_file(source)) {
            return Copied::none;
        }
        LimitedStream stream(source, LimitedStream::Reach::pictures);
        if (!stream.opened()) {
            return Copied::none;
        }
        const TagLib::FileRef from = open_by_format(stream, source, false);
        if (from.isNull()) {
            return Copied::none;
        }
        for (const auto& picture : from.complexProperties("PICTURE")) {
            if (!picture.value("data").toByteVector().isEmpty()) {
                pictures.append(picture);
            }
        }
    } catch (const std::exception&) {
        // A source whose pictures cannot be read: the song goes without them.
        return Copied::none;
    }
    if (pictures.isEmpty()) {
        return Copied::none;
    }
    try {
        const Copied saved = save_pictures(output, pictures);
        return saved == Copied::copied && !holds_pictures(output) ? Copied::failed : saved;
    } catch (const std::exception&) {
        return Copied::failed;
    }
}

Copied copy_missing_tags(const std::filesystem::path& source, const std::filesystem::path& output) {
    silence_taglib();
    TagLib::PropertyMap carried;
    try {
        carried = carried_tags(source);
    } catch (const std::exception&) {
        // A source whose tags cannot be read: the song goes without them.
        return Copied::none;
    }
    try {
        const std::optional<TagLib::StringList> added = save_missing_tags(output, carried);
        if (added && added->isEmpty()) {
            return Copied::none;
        }
        return added && holds_tags(output, *added) ? Copied::copied : Copied::failed;
    } catch (const std::exception&) {
        return Copied::failed;
    }
}

} // namespace tidystick
