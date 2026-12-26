// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_tags.h"
#include "file_size_limit.h"

#include <QByteArray>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QTemporaryDir>
#include <QTest>

#include <taglib/fileref.h>
#include <taglib/tbytevector.h>
#include <taglib/tpropertymap.h>
#include <taglib/tvariant.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <random>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

using tidystick::AudioFormat;
using tidystick::AudioTags;
using tidystick::copy_pictures;
using tidystick::Copied;
using tidystick::copy_missing_tags;
using tidystick::read_audio_tags;
using tidystick::read_sound_length;

namespace {

constexpr std::chrono::seconds fixture_length{5};
constexpr unsigned seed = 1;
constexpr int bits_a_byte = 8;
constexpr int bits_of_syncsafe = 7;
constexpr char extended_header = 0x40;
constexpr auto made_safe = static_cast<char>(0x80);
constexpr qsizetype extended_header_bytes = 6;
constexpr qsizetype picture_bytes = 100'000;
constexpr qsizetype padding_bytes = 100;
// Of the tag at a file's end: its title, and what is between that and the track.
constexpr qsizetype old_title_bytes = 30;
constexpr qsizetype old_other_bytes = 92;
// The whole ID3v1 tag at a file's end.
constexpr qsizetype id3v1_bytes = 128;
// TagLib takes a file for MP3 only where a valid frame header follows the tag: MPEG 1 layer 3, 128 kbit/s, 44.1 kHz,
// which makes frames of 417 bytes.
constexpr qsizetype mpeg_frame_bytes = 417;
constexpr int mpeg_frames = 4;
constexpr double mpeg_frame_milliseconds = 1152 * 1000.0 / 44'100;
constexpr int song_frames = 100;
// Behind the header of such a frame and what layer 3 keeps of two channels.
constexpr qsizetype xing_header_at = 36;
constexpr qsizetype long_padding_bytes = 64 << 10;
constexpr qsizetype lyrics_bytes = 4000;
constexpr int lyrics_size_digits = 6;
constexpr qsizetype ape_flags_from_the_end = 12;
constexpr qsizetype ape_size_from_the_end = 20;
// More than the end of a tag that a reader looks for, before which too little is left to hold it.
constexpr qsizetype most_bytes_left = 40;
// The first page of an Ogg file of Vorbis: a header with one piece, and the codec's first packet.
constexpr qsizetype ogg_first_page_bytes = 28 + 30;
constexpr qsizetype ogg_cut_header_bytes = 10;
// Of tests/audio/song.ogg: what comes before its first page of sound.
constexpr qsizetype ogg_tags_end = 3588;
// Frame headers with no frame behind them that take some half a minute to try, and a stop amid them.
constexpr qsizetype slow_headers = 4 << 20;
constexpr std::chrono::milliseconds time_to_stop{200};
constexpr std::chrono::seconds most_time_to_stop{8};
// A cover far above what the reader takes in, in a tag or a block: the reader must not read it.
constexpr qsizetype huge_picture_bytes = 20 << 20;
// A FLAC block is at most 16 MiB long.
constexpr qsizetype huge_flac_picture_bytes = 12 << 20;
// What a file with a huge cover holds besides it, at most.
constexpr qsizetype most_bytes_beside_the_cover = 64 << 10;
constexpr qsizetype most_bytes_for_a_title = 1 << 20;
// The reader's caps (core/audio_tags.cpp): 8 MiB read from a file, 32 MiB handed out; a tag past either has no title.
constexpr qsizetype mebibyte = 1 << 20;
constexpr qsizetype text_frames_over_the_read_cap = 9 * mebibyte;
constexpr qsizetype text_frames_under_the_read_cap = 6 * mebibyte;
constexpr qsizetype text_frame_bytes = mebibyte;
constexpr qsizetype given_cap_bytes = 32 * mebibyte;
constexpr qsizetype ogg_comment_over_the_read_cap = 8 * mebibyte;
constexpr qsizetype ogg_comment_under_the_read_cap = 5 * mebibyte;
constexpr int ogg_page_header_bytes = 27;
constexpr int ogg_segment_bytes = 255;
constexpr int ogg_most_segments = 255;
constexpr int ogg_flags_offset = 5;
constexpr int ogg_sequence_offset = 18;
constexpr int ogg_crc_offset = 22;
constexpr int ogg_segment_count_offset = 26;
constexpr quint32 ogg_crc_polynomial = 0x04c11db7;
constexpr quint32 ogg_crc_top_bit = 0x80000000;
constexpr char ogg_continued = 1;
constexpr int ogg_field_bytes = 4;
constexpr quint32 vorbis_comment_count = 2;
constexpr int crc_top_byte_shift = 24;
constexpr char vorbis_comment_packet_type = 3;
constexpr char vorbis_framing_bit = 1;
// The fixtures of other formats are made by ffmpeg from a sine of 2 s (title "Prší, prší", track 3/12, disc 2):
//   wma: -c:a wmav2 -b:a 24k; aiff: -c:a pcm_s16be -write_id3v2 1; wv: -c:a wavpack; aac: -c:a aac -b:a 8k
//   -write_id3v2 1 -f adts; song.oga: -c:a flac -f ogg (44.1 kHz); speex.ogg: -c:a libspeex (16 kHz); alac.m4a: -c:a alac -f ipod; id3.wav: -c:a pcm_s16le -write_id3v2 1 (at 8000 Hz, mono);
//   song.mp2: -c:a mp2 -b:a 16k (16 kHz) behind the ID3v2 tag of an MP3 made so, as ffmpeg writes none there.
constexpr std::chrono::seconds other_length{2};
constexpr int flac_marker_bytes = 4;
constexpr int flac_block_header_bytes = 4;
constexpr int flac_streaminfo_bytes = 34;
constexpr char flac_picture_type = 6;
constexpr int flac_length_bytes = 3;
constexpr quint32 picture_front_cover = 3;
constexpr qsizetype small_picture_bytes = 100;
// MP4's data type of a PNG picture, and the reserved bytes of a handler box after its type.
constexpr quint32 mp4_png_type = 14;
constexpr qsizetype mp4_handler_reserved_bytes = 12;
// Inside the fixture song.wav's data chunk.
constexpr qsizetype wav_data_start = 100;
constexpr qsizetype aiff_header_bytes = 12;
constexpr qsizetype aiff_chunk_header_bytes = 8;
constexpr quint32 ape_binary_item = 2;
constexpr qsizetype mp3_plain_size_picture_bytes = 200'000;
constexpr qsizetype musepack_padding_bytes = 200;
constexpr qsizetype monkeys_audio_bytes = 64;
constexpr qsizetype id3_picture_head_bytes = 13;
constexpr qsizetype mp4_box_header_bytes = 8;
constexpr quint32 mp4_minor_version = 512;
// In a movie header ("mvhd") of version 0, behind its name.
constexpr qsizetype mp4_ticks_at = 12;
constexpr qsizetype mp4_length_at = 16;
constexpr qsizetype mp4_audio_bytes = 1000;
constexpr quint32 png_name_bytes = 9;
// A FLAC picture block's width, height, depth and colour count.
constexpr qsizetype flac_picture_fields_bytes = 16;
constexpr qsizetype ape_reserved_bytes = 8;
constexpr quint32 ape_version = 2000;
constexpr quint32 ape_footer_bytes = 32;
constexpr quint32 ape_has_header = 0x80000000;
constexpr quint32 ape_is_header = 0x20000000;
constexpr quint32 frames_of_musepack = 100;
constexpr quint32 monkeys_version = 3990;
constexpr quint32 monkeys_descriptor_bytes = 52;
constexpr quint32 monkeys_header_bytes = 24;
// The descriptor's name, version and three sizes.
constexpr quint32 monkeys_descriptor_fixed_bytes = 16;
// The fixtures a conversion's output can be, as copy_pictures gets it: one of each format TagLib saves pictures into
// (WAV takes none, and ALAC is an M4A file).
constexpr std::array<const char*, 4> copy_targets = {"cbr.mp3", "song.flac", "song.m4a", "song.ogg"};

QString fixture(const QString& name) {
    return QStringLiteral(TIDYSTICK_TESTS "/audio/") + name;
}

// The fixture is there: a missing one fails the test here, not as an empty file read later.
QByteArray contents(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        QTest::qFail(qPrintable(QStringLiteral("no fixture: ") + path), __FILE__, __LINE__);
    }
    return file.readAll();
}

QByteArray big(quint32 number) {
    QByteArray bytes;
    for (int shift = 3 * bits_a_byte; shift >= 0; shift -= bits_a_byte) {
        bytes.append(static_cast<char>(number >> static_cast<unsigned>(shift)));
    }
    return bytes;
}

QByteArray le32(quint32 number) {
    QByteArray bytes;
    for (int shift = 0; shift < 4 * bits_a_byte; shift += bits_a_byte) {
        bytes.append(static_cast<char>(number >> static_cast<unsigned>(shift)));
    }
    return bytes;
}

// An APE tag version 2 with its header, of the given items, and its footer.
QByteArray ape_tag(const QByteArray& items, quint32 count = 1) {
    const auto part = [&items, count](quint32 flags) {
        return QByteArray("APETAGEX") + le32(ape_version) + le32(static_cast<quint32>(items.size()) + ape_footer_bytes) + le32(count) + le32(flags) +
               QByteArray(ape_reserved_bytes, '\0');
    };
    return part(ape_has_header | ape_is_header) + items + part(ape_has_header);
}

// An APE item: value size, flags, key, a zero byte, value.
QByteArray ape_item(const QByteArray& key, const QByteArray& value, quint32 flags) {
    return le32(static_cast<quint32>(value.size())) + le32(flags) + key + QByteArray(1, '\0') + value;
}

// The ends of tags without a header that say the tag starts `claimed` bytes before them.
QByteArray ape_end_claiming(qsizetype claimed) {
    QByteArray footer = ape_tag({}).last(ape_footer_bytes);
    footer.replace(footer.size() - ape_size_from_the_end, 4, le32(static_cast<quint32>(claimed + ape_footer_bytes)));
    return footer.replace(footer.size() - ape_flags_from_the_end, 4, le32(0));
}

QByteArray lyrics_end_claiming(qsizetype claimed) {
    return QByteArray::number(claimed).rightJustified(lyrics_size_digits, '0') + "LYRICS200";
}

QByteArray syncsafe(quint32 number) {
    QByteArray bytes;
    for (int shift = 3 * bits_of_syncsafe; shift >= 0; shift -= bits_of_syncsafe) {
        bytes.append(static_cast<char>((number >> static_cast<unsigned>(shift)) & ((1U << bits_of_syncsafe) - 1)));
    }
    return bytes;
}

QByteArray id3_tag(char version, char flags, const QByteArray& frames) {
    return QByteArray("ID3") + version + '\0' + flags + syncsafe(static_cast<quint32>(frames.size())) + frames;
}

QByteArray frame_3(const QByteArray& name, const QByteArray& text, const QByteArray& flags = QByteArray(2, '\0')) {
    return name + big(static_cast<quint32>(text.size())) + flags + text;
}

QByteArray frame_4(const QByteArray& name, const QByteArray& text) {
    return name + syncsafe(static_cast<quint32>(text.size())) + QByteArray(2, '\0') + text;
}

// An ID3v2 picture frame of the given size.
QByteArray picture_data(qsizetype size) {
    const QByteArray head("\x00image/png\x00\x03\x00", id3_picture_head_bytes);
    return head + QByteArray(size - head.size(), 'x');
}

// A WAV file whose only chunk is an ID3 tag: a RIFF header, "WAVE", the "id3 " chunk. RIFF's chunks are a name and a
// size, little endian, padded to an even size.
QByteArray wav_with_id3(const QByteArray& tag) {
    const QByteArray chunk = QByteArray("id3 ") + le32(static_cast<quint32>(tag.size())) + tag + QByteArray(tag.size() & 1, '\0');
    const QByteArray body = QByteArray("WAVE") + chunk;
    return QByteArray("RIFF") + le32(static_cast<quint32>(body.size())) + body;
}

// The fixture song.wma with a padding object of `padding` bytes put at the end of its header object: what a big
// object in an ASF header costs the reader. An object's GUID and size are little endian; the header's size counts its
// own 30 bytes and every object in it.
QByteArray wma_with_big_object(qsizetype padding) {
    // An ASF object's GUID is 16 bytes and its size field 8, both little endian; the header of an object is those.
    constexpr qsizetype guid_bytes = 16;
    constexpr qsizetype size_field_bytes = 8;
    constexpr qsizetype object_header_bytes = guid_bytes + size_field_bytes;
    const auto le64 = [](quint64 number) {
        QByteArray bytes;
        for (int shift = 0; shift < size_field_bytes * bits_a_byte; shift += bits_a_byte) {
            bytes.append(static_cast<char>(number >> static_cast<unsigned>(shift)));
        }
        return bytes;
    };
    const QByteArray padding_guid("\x74\xD4\x06\x18\xDF\xCA\x09\x45\xA4\xBA\x9A\xAB\xCB\x96\xAA\xE8", guid_bytes);
    QByteArray song = contents(fixture(QStringLiteral("song.wma")));
    // The header object's size, the 8 bytes behind its GUID.
    quint64 header_size = 0;
    for (int byte = size_field_bytes - 1; byte >= 0; --byte) {
        header_size = (header_size << bits_a_byte) | static_cast<unsigned char>(song[guid_bytes + byte]);
    }
    const QByteArray filler = padding_guid + le64(object_header_bytes + padding) + QByteArray(padding, '\0');
    song.replace(guid_bytes, size_field_bytes, le64(header_size + filler.size()));
    return song.insert(static_cast<qsizetype>(header_size), filler);
}

// The fixture song.aiff with its ID3 chunk made over: `tag` in its place. AIFF's chunks are a name and a size, big
// endian, padded to an even size.
QByteArray aiff_with_id3(const QByteArray& tag) {
    const QByteArray song = contents(fixture(QStringLiteral("song.aiff")));
    QByteArray chunks;
    for (qsizetype at = aiff_header_bytes; at + aiff_chunk_header_bytes <= song.size();) {
        const QByteArray name = song.mid(at, 4);
        const auto size = static_cast<qsizetype>(qFromBigEndian<quint32>(song.mid(at + 4, 4).constData()));
        const qsizetype padded = size + (size & 1);
        if (name != "ID3 ") {
            chunks += song.mid(at, aiff_chunk_header_bytes + padded);
        }
        at += aiff_chunk_header_bytes + padded;
    }
    chunks += QByteArray("ID3 ") + big(static_cast<quint32>(tag.size())) + tag + QByteArray(tag.size() & 1, '\0');
    return QByteArray("FORM") + big(static_cast<quint32>(chunks.size() + 4)) + QByteArray("AIFF") + chunks;
}

// A box of MP4: size, name, contents.
QByteArray box(const QByteArray& name, const QByteArray& contents) {
    return big(static_cast<quint32>(mp4_box_header_bytes + contents.size())) + name + contents;
}

// A file of MP4 that has a title and a cover of `cover_bytes`, the cover before the title or behind it. Made by hand.
QByteArray mp4_with_cover(qsizetype cover_bytes, bool cover_first) {
    const QByteArray title = box("\xa9nam", box("data", big(1) + big(0) + QByteArray("Titulok")));
    const QByteArray cover = box("covr", box("data", big(mp4_png_type) + big(0) + QByteArray(cover_bytes, 'x')));
    const QByteArray list = box("ilst", cover_first ? cover + title : title + cover);
    const QByteArray handler = box("hdlr", big(0) + big(0) + QByteArray("mdir") + QByteArray(mp4_handler_reserved_bytes, '\0') + QByteArray(1, '\0'));
    return box("ftyp", QByteArray("M4A ") + big(mp4_minor_version) + QByteArray("M4A isom")) +
           box("moov", box("udta", box("meta", big(0) + handler + list))) + box("mdat", QByteArray(mp4_audio_bytes, '\0'));
}

// The fixture song.flac with a picture block of `size` bytes put right behind its STREAMINFO block.
QByteArray flac_with_picture(qsizetype size) {
    QByteArray song = contents(fixture(QStringLiteral("song.flac")));
    QByteArray picture = big(picture_front_cover) + big(png_name_bytes) + QByteArray("image/png") + big(0) + QByteArray(flac_picture_fields_bytes, '\0') +
                         big(static_cast<quint32>(size)) + QByteArray(size, 'x');
    const QByteArray block_length = big(static_cast<quint32>(picture.size())).last(flac_length_bytes);
    picture = QByteArray(1, flac_picture_type) + block_length + picture;
    return song.insert(flac_marker_bytes + flac_block_header_bytes + flac_streaminfo_bytes, picture);
}

// The CRC an Ogg page carries: 32 bits, polynomial 0x04c11db7, no reflection, no final xor, over the page with its
// own field zero.
quint32 ogg_crc(const QByteArray& page) {
    quint32 crc = 0;
    for (const char byte : page) {
        crc ^= static_cast<quint32>(static_cast<unsigned char>(byte)) << crc_top_byte_shift;
        for (int bit = 0; bit < bits_a_byte; ++bit) {
            crc = (crc & ogg_crc_top_bit) != 0 ? (crc << 1U) ^ ogg_crc_polynomial : crc << 1U;
        }
    }
    return crc;
}

// One Ogg page of the header's kind (its first 27 bytes), with the segment table and data given, and the sequence
// number and the checksum set.
QByteArray ogg_page(QByteArray header, const QByteArray& segment_table, const QByteArray& data, quint32 sequence) {
    header.replace(ogg_sequence_offset, ogg_field_bytes, le32(sequence));
    header.replace(ogg_crc_offset, ogg_field_bytes, le32(0));
    header[ogg_segment_count_offset] = static_cast<char>(segment_table.size());
    QByteArray page = header + segment_table + data;
    page.replace(ogg_crc_offset, ogg_field_bytes, le32(ogg_crc(page)));
    return page;
}

// Where the page at `at` of an Ogg file ends, and the bytes its segments hold.
struct OggPage {
    qsizetype table_at;
    int segments;
    qsizetype data_at;
    qsizetype data_bytes;
    qsizetype end;
};

OggPage ogg_page_at(const QByteArray& file, qsizetype at) {
    OggPage page{};
    page.table_at = at + ogg_page_header_bytes;
    page.segments = static_cast<unsigned char>(file[at + ogg_segment_count_offset]);
    page.data_at = page.table_at + page.segments;
    for (int index = 0; index < page.segments; ++index) {
        page.data_bytes += static_cast<unsigned char>(file[page.table_at + index]);
    }
    page.end = page.data_at + page.data_bytes;
    return page;
}

// The file with a true checksum on every page that is still whole: damage that gets past that check.
QByteArray with_true_checksums(QByteArray file) {
    for (qsizetype at = file.indexOf("OggS"); at >= 0 && at + ogg_page_header_bytes <= file.size();) {
        const qsizetype segments = static_cast<unsigned char>(file[at + ogg_segment_count_offset]);
        const bool has_table = at + ogg_page_header_bytes + segments <= file.size();
        const qsizetype end = has_table ? ogg_page_at(file, at).end : file.size() + 1;
        if (end <= file.size()) {
            file.replace(at + ogg_crc_offset, ogg_field_bytes, le32(0));
            file.replace(at + ogg_crc_offset, ogg_field_bytes, le32(ogg_crc(file.sliced(at, end - at))));
        }
        at = file.indexOf("OggS", end <= file.size() ? end : at + 1);
    }
    return file;
}

// The fixture song.ogg with its comment packet made over: a field of `filler_bytes` and then the title "Titulok", so
// that a reader that gives up inside the filler never gets to the title; it takes as many pages as it needs.
// The setup packet and the audio pages follow as they were, renumbered.
QByteArray ogg_with_comment(qsizetype filler_bytes) {
    const QByteArray song = contents(fixture(QStringLiteral("song.ogg")));
    const OggPage identification = ogg_page_at(song, 0);
    // The second page holds the old comment packet, which ends at its first segment under 255, and the setup packet.
    const OggPage old = ogg_page_at(song, identification.end);
    qsizetype comment_bytes = 0;
    int comment_segments = 0;
    while (comment_segments < old.segments) {
        const auto segment = static_cast<unsigned char>(song[old.table_at + comment_segments]);
        comment_bytes += segment;
        ++comment_segments;
        if (segment < ogg_segment_bytes) {
            break;
        }
    }
    const QByteArray setup_table = song.mid(old.table_at + comment_segments, old.segments - comment_segments);
    const QByteArray setup_data = song.mid(old.data_at + comment_bytes, old.data_bytes - comment_bytes);
    const QByteArray vendor("tidystick");
    const QByteArray title("TITLE=Titulok");
    const QByteArray filler = QByteArray("FILLER=") + QByteArray(filler_bytes, 'x');
    const QByteArray packet = QByteArray(1, vorbis_comment_packet_type) + "vorbis" + le32(static_cast<quint32>(vendor.size())) + vendor + le32(vorbis_comment_count) +
                              le32(static_cast<quint32>(filler.size())) + filler + le32(static_cast<quint32>(title.size())) + title +
                              QByteArray(1, vorbis_framing_bit);
    QByteArray out = song.left(identification.end);
    quint32 sequence = 1;
    const QByteArray header = song.mid(identification.end, ogg_page_header_bytes);
    // The comment packet over pages of at most 255 segments; a packet whose last segment is full ends in an empty one.
    bool ended = false;
    for (qsizetype at = 0; !ended;) {
        QByteArray table;
        qsizetype taken = 0;
        while (table.size() < ogg_most_segments && at + taken < packet.size()) {
            const qsizetype piece = std::min<qsizetype>(ogg_segment_bytes, packet.size() - at - taken);
            table.append(static_cast<char>(piece));
            taken += piece;
        }
        // A last segment of 255 bytes says the packet goes on: an empty segment ends it, on a page of its own when this
        // one is full.
        if (at + taken == packet.size()) {
            const bool open_ended = table.isEmpty() || static_cast<unsigned char>(table.back()) == ogg_segment_bytes;
            if (open_ended && table.size() < ogg_most_segments) {
                table.append('\0');
            }
            ended = !open_ended || table.back() == '\0';
        }
        QByteArray page_header = header;
        page_header[ogg_flags_offset] = at == 0 ? '\0' : ogg_continued;
        out += ogg_page(page_header, table, packet.mid(at, taken), sequence++);
        at += taken;
    }
    QByteArray setup_header = header;
    setup_header[ogg_flags_offset] = '\0';
    out += ogg_page(setup_header, setup_table, setup_data, sequence++);
    for (qsizetype at = old.end; at < song.size();) {
        const OggPage audio = ogg_page_at(song, at);
        out += ogg_page(song.mid(at, ogg_page_header_bytes), song.mid(audio.table_at, audio.segments), song.mid(audio.data_at, audio.data_bytes), sequence++);
        at = audio.end;
    }
    return out;
}

// Bytes this process has read from files so far, as the kernel counts them.
qint64 bytes_read_so_far() {
    std::ifstream io("/proc/self/io");
    std::string key;
    qint64 value = 0;
    while (io >> key >> value) {
        if (key == "rchar:") {
            return value;
        }
    }
    return -1;
}

QByteArray mpeg_audio(int frames = mpeg_frames) {
    QByteArray frame("\xff\xfb\x90\x00", 4);
    frame.append(QByteArray(mpeg_frame_bytes - frame.size(), '\0'));
    return frame.repeated(frames);
}

std::chrono::milliseconds mpeg_time(int frames) {
    return std::chrono::milliseconds(std::llround(frames * mpeg_frame_milliseconds));
}

// All the pictures' bytes in a file.
qsizetype picture_bytes_in(const QString& path) {
    const TagLib::FileRef reader(path.toStdString().c_str(), false);
    qsizetype bytes = 0;
    if (!reader.isNull()) {
        const auto pictures = reader.complexProperties("PICTURE");
        for (const auto& picture : pictures) {
            bytes += picture.value("data").toByteVector().size();
        }
    }
    return bytes;
}

// Frames of MPEG-1 layer I at 288 kbit/s and 44.1 kHz, with a CRC (without one the second byte is 0xff, which TagLib
// never takes for a frame's start): floor(384 samples * 288000 / 8 / 44100) bytes each, as TagLib counts them.
QByteArray mpeg_layer_1_audio() {
    constexpr qsizetype layer_1_frame_bytes = 313;
    QByteArray frame("\xff\xfe\x90\x00", 4);
    frame.append(QByteArray(layer_1_frame_bytes - frame.size(), '\0'));
    return frame.repeated(mpeg_frames);
}

// Its second quarter overwritten.
QByteArray damaged_middle(const QByteArray& audio) {
    const qsizetype quarter = audio.size() / mpeg_frame_bytes / 4 * mpeg_frame_bytes;
    QByteArray damaged = audio;
    return damaged.replace(quarter, quarter, QByteArray(quarter, 'x'));
}

class AudioTagsTest : public QObject {
    Q_OBJECT

private slots:
    void reads_every_format_data() {
        QTest::addColumn<QString>("name");
        QTest::addColumn<int>("disc");
        QTest::addColumn<std::chrono::seconds>("length");
        QTest::addColumn<AudioFormat>("format");
        for (const auto& [name, format] : {std::pair{"cbr.mp3", AudioFormat::mp3}, std::pair{"vbr.mp3", AudioFormat::mp3},
                                           std::pair{"song.flac", AudioFormat::flac}, std::pair{"song.ogg", AudioFormat::ogg_vorbis},
                                           std::pair{"song.opus", AudioFormat::opus}, std::pair{"song.m4a", AudioFormat::aac}}) {
            QTest::newRow(name) << QString::fromLatin1(name) << 2 << fixture_length << format;
        }
        for (const auto& [name, format] : {std::pair{"song.wma", AudioFormat::wma}, std::pair{"song.aiff", AudioFormat::aiff},
                                           std::pair{"song.wv", AudioFormat::wavpack}, std::pair{"alac.m4a", AudioFormat::alac},
                                           std::pair{"speex.ogg", AudioFormat::speex}, std::pair{"song.mp2", AudioFormat::mp2}}) {
            QTest::newRow(name) << QString::fromLatin1(name) << 2 << other_length << format;
        }
    }

    void reads_every_format() {
        QFETCH(const QString, name);
        QFETCH(const int, disc);
        QFETCH(const std::chrono::seconds, length);
        QFETCH(const AudioFormat, format);
        const auto tags = read_audio_tags(fixture(name).toStdString());
        QVERIFY(tags);
        QCOMPARE(tags->title, QStringLiteral("Prší, prší"));
        QCOMPARE(tags->track, 3);
        QCOMPARE(tags->disc, disc);
        QCOMPARE(tags->length, length);
        QCOMPARE(tags->format, format);
    }

    // An AAC stream has no length to read, and TagLib reads no disc number from the ID3 tag of a WAV file.
    void reads_what_these_formats_hold() {
        const auto stream = read_audio_tags(fixture(QStringLiteral("song.aac")).toStdString());
        QVERIFY(stream);
        QCOMPARE(stream->title, QStringLiteral("Prší, prší"));
        QCOMPARE(stream->track, 3);
        QVERIFY(!stream->length);
        QCOMPARE(stream->format, AudioFormat::aac);
        QVERIFY(!stream->in_ogg);
        // Nor has FLAC in an Ogg file.
        const auto ogg_flac = read_audio_tags(fixture(QStringLiteral("song.oga")).toStdString());
        QVERIFY(ogg_flac);
        QCOMPARE(ogg_flac->title, QStringLiteral("Prší, prší"));
        QVERIFY(!ogg_flac->length);
        QCOMPARE(ogg_flac->format, AudioFormat::flac);
        QVERIFY(ogg_flac->in_ogg);
        const auto wav = read_audio_tags(fixture(QStringLiteral("id3.wav")).toStdString());
        QVERIFY(wav);
        QCOMPARE(wav->title, QStringLiteral("Prší, prší"));
        QCOMPARE(wav->track, 3);
        QCOMPARE(wav->length, other_length);
        QCOMPARE(wav->format, AudioFormat::wav);
    }

    // Musepack and Monkey's Audio: no encoder at hand, so these are headers and an APE tag made by hand (the tag is
    // what holds the title in both). TagLib needs the header of Musepack SV7 and Monkey's Audio's descriptor.
    void reads_the_title_of_ape_and_musepack() {
        const QByteArray title = QStringLiteral("Prší, prší").toUtf8();
        const QByteArray item = le32(static_cast<quint32>(title.size())) + le32(0) + QByteArray("Title\0", 6) + title;
        const QByteArray musepack = QByteArray("MP+\x07", 4) + le32(frames_of_musepack) + QByteArray(musepack_padding_bytes, '\0') + ape_tag(item);
        const auto from_musepack = read_audio_tags(write_file(musepack, QStringLiteral("song.mpc")).toStdString());
        QVERIFY(from_musepack);
        QCOMPARE(from_musepack->title, QStringLiteral("Prší, prší"));
        QCOMPARE(from_musepack->format, AudioFormat::musepack);
        const QByteArray descriptor = QByteArray("MAC ") + le32(monkeys_version) + le32(monkeys_descriptor_bytes) + le32(monkeys_header_bytes) +
                                      QByteArray(monkeys_descriptor_bytes - monkeys_descriptor_fixed_bytes, '\0');
        const QByteArray monkeys = descriptor + QByteArray(monkeys_header_bytes + monkeys_audio_bytes, '\0') + ape_tag(item);
        const auto from_monkeys = read_audio_tags(write_file(monkeys, QStringLiteral("song.ape")).toStdString());
        QVERIFY(from_monkeys);
        QCOMPARE(from_monkeys->title, QStringLiteral("Prší, prší"));
        QCOMPARE(from_monkeys->format, AudioFormat::ape);
    }

    // A cover is not read: its 20 MB stay on the drive, in an ID3 tag (also before the title), a FLAC block or an
    // MP4 item, and the title is found all the same.
    void leaves_a_huge_cover_alone_data() {
        QTest::addColumn<QByteArray>("file");
        QTest::addColumn<QString>("ending");
        QTest::addColumn<QString>("title");
        const QByteArray title_frame = frame_3("TIT2", "\x03Titulok");
        const QByteArray title_frame_4 = frame_4("TIT2", "\x03Titulok");
        QTest::newRow("2.3, cover first") << id3_tag(3, 0, frame_3("APIC", picture_data(huge_picture_bytes)) + title_frame) + mpeg_audio() << "mp3" << QStringLiteral("Titulok");
        QTest::newRow("2.3, cover last") << id3_tag(3, 0, title_frame + frame_3("APIC", picture_data(huge_picture_bytes))) + mpeg_audio() << "mp3" << QStringLiteral("Titulok");
        QTest::newRow("2.4, cover first") << id3_tag(4, 0, frame_4("APIC", picture_data(huge_picture_bytes)) + title_frame_4) + mpeg_audio() << "mp3" << QStringLiteral("Titulok");
        // Not walked, so cut after its first 64 KiB: the title lies before.
        QTest::newRow("2.3, a tag made safe as a whole, cover last")
            << id3_tag(3, made_safe, title_frame + frame_3("APIC", picture_data(huge_picture_bytes))) + mpeg_audio() << "mp3" << QStringLiteral("Titulok");
        // A frame after the cover that is none, so that the walk gives up: the first 64 KiB of the tag are read.
        QTest::newRow("2.3, title, cover, then no frame")
            << id3_tag(3, 0, title_frame + frame_3("APIC", picture_data(huge_picture_bytes)) + QByteArray("no frame here")) + mpeg_audio() << "mp3"
            << QStringLiteral("Titulok");
        // Written by iTunes: version 2.4 with plain sizes.
        QTest::newRow("2.4, plain sizes, cover first")
            << id3_tag(4, 0, frame_3("APIC", picture_data(mp3_plain_size_picture_bytes)) + title_frame) + mpeg_audio() << "mp3" << QStringLiteral("Titulok");
        const QByteArray title_item = ape_item("Title", "Titulok", 0);
        const QByteArray cover_item = ape_item("Cover Art (Front)", picture_data(huge_picture_bytes), ape_binary_item);
        QTest::newRow("APE tag in Musepack, cover first")
            << QByteArray("MP+\x07", 4) + le32(frames_of_musepack) + QByteArray(musepack_padding_bytes, '\0') + ape_tag(cover_item + title_item, 2) << "mpc"
            << QStringLiteral("Titulok");
        QTest::newRow("ID3 chunk of AIFF, cover first")
            << aiff_with_id3(id3_tag(3, 0, frame_3("APIC", picture_data(huge_picture_bytes)) + title_frame)) << "aiff" << QStringLiteral("Titulok");
        QTest::newRow("ID3 chunk of WAV, cover first")
            << wav_with_id3(id3_tag(3, 0, frame_3("APIC", picture_data(huge_picture_bytes)) + title_frame)) << "wav" << QStringLiteral("Titulok");
        QTest::newRow("APE tag before the ID3v1 tag, cover first")
            << mpeg_audio() + ape_tag(cover_item + title_item, 2) + QByteArray("TAG") + QByteArray(id3v1_bytes - 3, '\0') << "mp3"
            << QStringLiteral("Titulok");
        QTest::newRow("ASF, big object in the header") << wma_with_big_object(2 * mebibyte) << "wma" << QStringLiteral("Prší, prší");
        QTest::newRow("FLAC") << flac_with_picture(huge_flac_picture_bytes) << "flac" << QStringLiteral("Prší, prší");
        QTest::newRow("MP4, cover first") << mp4_with_cover(huge_picture_bytes, true) << "m4a" << QStringLiteral("Titulok");
        QTest::newRow("MP4, cover last") << mp4_with_cover(huge_picture_bytes, false) << "m4a" << QStringLiteral("Titulok");
    }

    void leaves_a_huge_cover_alone() {
        QFETCH(const QByteArray, file);
        QFETCH(const QString, ending);
        QFETCH(const QString, title);
        const QString path = write_file(file, QStringLiteral("big.") + ending);
        const qint64 before = bytes_read_so_far();
        QVERIFY2(before >= 0, "the kernel's read count (/proc/self/io) is not readable");
        const auto tags = read_audio_tags(path.toStdString());
        const qint64 read = bytes_read_so_far() - before;
        QVERIFY(tags);
        QVERIFY2(read < most_bytes_for_a_title, qPrintable(QString::number(read)));
        QCOMPARE(tags->title, title);
    }

    void copies_a_huge_cover_data() {
        leaves_a_huge_cover_alone_data();
    }

    // The covers the title reader leaves alone, which copy_pictures reads whole (up to its own cap of 64 MiB); each row
    // into one target format, as megabytes of picture make the run long.
    void copies_a_huge_cover() {
        QFETCH(const QByteArray, file);
        QFETCH(const QString, ending);
        // The next test has FLAC, whose blocks are too small for most of these.
        const std::string_view row_target = copy_target_of_the_row();
        const Copy copy = copy_pictures_into(write_file(file, QStringLiteral("big.") + ending),
                                             row_target == "song.flac" ? "song.m4a" : row_target.data());
        // The WMA file's big object is no picture.
        const bool has_cover = ending != QStringLiteral("wma");
        QCOMPARE(copy.answer, has_cover ? Copied::copied : Copied::none);
        QCOMPARE(copy.picture_bytes > file.size() - most_bytes_beside_the_cover, has_cover);
    }

    // A FLAC block is at most 16 MiB long: a picture beyond that is left out of a FLAC copy, which stays readable, where
    // TagLib 2.0 writes it with its length cut; one that fits goes in.
    void copies_into_flac_only_the_pictures_that_fit_a_block_data() {
        QTest::addColumn<qsizetype>("picture_bytes");
        QTest::addColumn<bool>("goes_in");
        QTest::newRow("under 16 MiB") << huge_flac_picture_bytes << true;
        QTest::newRow("over 16 MiB") << huge_picture_bytes << false;
    }

    void copies_into_flac_only_the_pictures_that_fit_a_block() {
        QFETCH(const qsizetype, picture_bytes);
        QFETCH(const bool, goes_in);
        const QString source = write_file(id3_tag(3, 0, frame_3("APIC", picture_data(picture_bytes))) + mpeg_audio(), QStringLiteral("cover.mp3"));
        const QString output = m_directory.filePath(QStringLiteral("copy.flac"));
        QFile::remove(output);
        QVERIFY(QFile::copy(fixture(QStringLiteral("song.flac")), output));
        const qint64 bare = QFileInfo(output).size();
        QCOMPARE(copy_pictures(source.toStdString(), output.toStdString()),
                 goes_in ? Copied::copied : Copied::none);
        const auto tags = read_audio_tags(output.toStdString());
        QVERIFY(tags);
        QCOMPARE(tags->format, AudioFormat::flac);
        QCOMPARE(QFileInfo(output).size() > bare + picture_bytes / 2, goes_in);
    }

    // The caps of the reader: a tag that needs more than 8 MiB read, or more than 32 MiB handed out (the zeros of the
    // pictures it leaves out count), gives no title; each with its control under the cap, whose title is read.
    void stops_at_the_caps_data() {
        QTest::addColumn<QByteArray>("file");
        QTest::addColumn<QString>("ending");
        QTest::addColumn<QString>("title");
        const auto text_frames = [](qsizetype total) {
            QByteArray frames;
            for (qsizetype taken = 0; taken < total; taken += text_frame_bytes) {
                frames += frame_3("TXXX", QByteArray(text_frame_bytes, 'x'));
            }
            return frames;
        };
        const QByteArray title_frame = frame_3("TIT2", "\x03Titulok");
        const QString found = QStringLiteral("Titulok");
        static_assert(2 * huge_picture_bytes > given_cap_bytes);
        QTest::newRow("read cap: text frames over 8 MiB") << id3_tag(3, 0, text_frames(text_frames_over_the_read_cap) + title_frame) + mpeg_audio() << "mp3" << QString();
        QTest::newRow("read cap: control under it") << id3_tag(3, 0, text_frames(text_frames_under_the_read_cap) + title_frame) + mpeg_audio() << "mp3" << found;
        QTest::newRow("given cap: pictures over 32 MiB")
            << id3_tag(3, 0, title_frame + frame_3("APIC", picture_data(huge_picture_bytes)) + frame_3("APIC", picture_data(huge_picture_bytes))) + mpeg_audio() << "mp3"
            << QString();
        QTest::newRow("given cap: control, one picture under it")
            << id3_tag(3, 0, title_frame + frame_3("APIC", picture_data(huge_picture_bytes))) + mpeg_audio() << "mp3" << found;
        QTest::newRow("read cap: Ogg comment over it") << ogg_with_comment(ogg_comment_over_the_read_cap) << "ogg" << QString();
        QTest::newRow("read cap: Ogg control under it") << ogg_with_comment(ogg_comment_under_the_read_cap) << "ogg" << found;
    }

    void stops_at_the_caps() {
        QFETCH(const QByteArray, file);
        QFETCH(const QString, ending);
        QFETCH(const QString, title);
        const auto tags = read_audio_tags(write_file(file, QStringLiteral("capped.") + ending).toStdString());
        if (tags) {
            QCOMPARE(tags->title, title);
        } else {
            QVERIFY2(title.isEmpty(), "the file was not read at all");
        }
    }

    void copies_the_pictures_at_the_caps_data() {
        stops_at_the_caps_data();
    }

    void copies_the_pictures_at_the_caps() {
        QFETCH(const QByteArray, file);
        QFETCH(const QString, ending);
        const Copy copy = copy_pictures_into(write_file(file, QStringLiteral("capped.") + ending), copy_target_of_the_row());
        const qsizetype pictures = file.count("APIC");
        QCOMPARE(copy.answer, pictures > 0 ? Copied::copied : Copied::none);
        QVERIFY(copy.picture_bytes >= pictures * (huge_picture_bytes - id3_picture_head_bytes));
    }

    void reads_the_length_of_wav() {
        const auto tags = read_audio_tags(fixture(QStringLiteral("song.wav")).toStdString());
        QVERIFY(tags);
        QCOMPARE(tags->length, std::chrono::seconds(1));
        QCOMPARE(tags->format, AudioFormat::wav);
        QVERIFY(tags->title.isEmpty());
    }

    // What a copy is compared with. MPEG audio states no length, or that of its first song, so its frames are counted;
    // the one behind a tag holds no sound.
    void reads_how_long_the_sound_should_last_data() {
        QTest::addColumn<QByteArray>("file");
        QTest::addColumn<int>("frames");
        const QByteArray audio = mpeg_audio(song_frames);
        const QByteArray tag = id3_tag(3, 0, frame_3("TIT2", "\x03Titulok"));
        const QByteArray covered_tag = id3_tag(3, 0, frame_3("APIC", picture_data(picture_bytes)));
        const QByteArray old_tag = QByteArray("TAG") + QByteArray(id3v1_bytes - 3, '\0');
        const QByteArray item = ape_item("Title", "Titulok", 0);
        QTest::newRow("no tag") << audio << song_frames;
        QTest::newRow("tags at both ends") << tag + audio + ape_tag(item) + old_tag << song_frames - 1;
        QTest::newRow("two songs joined") << tag + audio + old_tag + covered_tag + audio + old_tag << 2 * (song_frames - 1);
        // A frame with a Xing header, which states that `song_frames` of sound follow.
        QByteArray stating = mpeg_audio(1);
        const QByteArray statement = QByteArray("Info\0\0\0\x03", 8) + big(song_frames) + big(static_cast<quint32>(audio.size()));
        stating.replace(xing_header_at, statement.size(), statement);
        const QByteArray padding(long_padding_bytes, '\0');
        QTest::newRow("the first frame states the length, no tag") << stating + audio << song_frames;
        QTest::newRow("padding behind a song that is complete") << tag + stating + audio + padding + old_tag << song_frames;
        // Three times the song, more than any padding is.
        constexpr int long_song = 3 * song_frames;
        const QByteArray zeros(long_song * mpeg_frame_bytes, '\0');
        QTest::newRow("two songs joined, all of the first one overwritten")
            << QByteArray(audio.size(), 'x') + stating + audio << 2 * song_frames;
        QTest::newRow("two songs joined, all of the first one behind its tag overwritten")
            << tag + QByteArray(audio.size(), 'x') + stating + audio << 2 * song_frames;
        QTest::newRow("two songs joined, zeros in place of the first one") << zeros + stating + audio << long_song + song_frames;
        QTest::newRow("padding between the tag and a song that is complete") << tag + padding + stating + audio << song_frames;
        QTest::newRow("padding before a song that is complete, no tag") << padding + stating + audio + old_tag << song_frames;
        // What is before the first frame is lost sound where the song does not prove that it has all of it.
        const int padding_frames = static_cast<int>(long_padding_bytes / mpeg_frame_bytes);
        const QByteArray frames_of_padding(padding_frames * mpeg_frame_bytes, '\0');
        QTest::newRow("padding before a song that states nothing") << frames_of_padding + audio << song_frames + padding_frames;
        QTest::newRow("padding before a song whose end is cut off")
            << frames_of_padding + stating + audio.chopped(mpeg_frame_bytes * 2) << song_frames - 2 + padding_frames;
        QTest::newRow("padding before a song that has more frames than it states")
            << frames_of_padding + stating + audio + audio << 2 * song_frames + padding_frames;
        QTest::newRow("padding before a complete song and another one, damaged")
            << padding + stating + audio + tag + stating + damaged_middle(audio) << 2 * song_frames;
        QTest::newRow("padding behind a song that is not complete")
            << stating + audio.chopped(audio.size() / 2) + QByteArray(audio.size() / 2, '\0') << song_frames;
        const QByteArray damaged_start = QByteArray(audio.size() / 2, 'x') + audio.first(audio.size() / 2);
        QTest::newRow("two songs joined, the second one's start overwritten") << stating + audio + damaged_start << 2 * song_frames;
        QTest::newRow("two songs joined, all of the second one behind its tag overwritten")
            << stating + audio + covered_tag + QByteArray(audio.size(), 'x') << 2 * song_frames;
        QTest::newRow("two songs joined, neither with a tag") << stating + audio + stating + audio << 2 * song_frames;
        // As version 1 of it.
        const QByteArray cover_item = ape_item("Cover Art (Front)", QByteArray(picture_bytes, 'x'), ape_binary_item);
        QByteArray headless = ape_tag(cover_item).mid(ape_footer_bytes);
        headless.replace(headless.size() - ape_flags_from_the_end, 4, le32(0));
        QTest::newRow("an APE tag without a header") << audio + headless + old_tag << song_frames;
        const QByteArray lyrics = "LYRICSBEGIN" + QByteArray(lyrics_bytes, 'x');
        QTest::newRow("a Lyrics3 tag, version 1") << audio + lyrics + "LYRICSEND" + old_tag << song_frames;
        QTest::newRow("a Lyrics3 tag, version 2")
            << audio + lyrics + QByteArray::number(lyrics.size()).rightJustified(lyrics_size_digits, '0') + "LYRICS200" + old_tag << song_frames;
        QTest::newRow("an empty file") << QByteArray() << 0;
        QTest::newRow("AAC in LATM that holds what looks like frames") << QByteArray("\x56\xe0") + audio << 0;
        QTest::newRow("no frame") << tag + QByteArray(picture_bytes, 'x') << 0;
        constexpr int quarter = song_frames / 4;
        QTest::newRow("the second quarter overwritten") << damaged_middle(audio) << song_frames;
        QTest::newRow("zeros behind the first quarter")
            << audio.first(quarter * mpeg_frame_bytes) + QByteArray((song_frames - quarter) * mpeg_frame_bytes, '\0') << song_frames;
        // Longer than what is searched at a time.
        constexpr int long_damage_frames = 200;
        QTest::newRow("long damage between two songs")
            << audio + QByteArray(long_damage_frames * mpeg_frame_bytes, 'x') + audio << (2 * song_frames) + long_damage_frames;
    }

    void reads_how_long_the_sound_should_last() {
        QFETCH(const QByteArray, file);
        QFETCH(const int, frames);
        const auto length = read_sound_length(write_file(file, QStringLiteral("song.mp3")).toStdString());
        QCOMPARE(length.has_value(), frames > 0);
        if (length) {
            QCOMPARE(*length, mpeg_time(frames));
        }
    }

    // Such a tag is damaged or none, and the sound before it is there.
    void an_end_tag_that_claims_the_whole_file_is_not_believed() {
        const QByteArray audio = mpeg_audio(song_frames);
        for (const QByteArray& end : {ape_end_claiming(audio.size()), lyrics_end_claiming(audio.size())}) {
            const auto length = read_sound_length(write_file(audio + end, QStringLiteral("song.mp3")).toStdString());
            QVERIFY(length);
            // The end itself counts as a little lost sound.
            QVERIFY(*length >= mpeg_time(song_frames) && *length < mpeg_time(song_frames + 1));
        }
    }

    // An Ogg file states the time of its last page alone. Files of four codecs joined, damaged and cut; what is no whole page
    // counts at the rate of the sound, which in files as small as these makes much of the tags in it.
    void adds_up_the_songs_of_an_ogg_file_data() {
        QTest::addColumn<QByteArray>("file");
        QTest::addColumn<std::chrono::milliseconds>("least");
        QTest::addColumn<std::chrono::milliseconds>("most");
        const QByteArray vorbis = contents(fixture(QStringLiteral("song.ogg")));
        const QByteArray opus = contents(fixture(QStringLiteral("song.opus")));
        const QByteArray speex = contents(fixture(QStringLiteral("speex.ogg")));
        const QByteArray flac = contents(fixture(QStringLiteral("song.oga")));
        constexpr std::chrono::milliseconds speex_length{1991};
        const auto exactly = [](const char* name, const QByteArray& file, std::chrono::milliseconds length) {
            QTest::newRow(name) << file << length << length;
        };
        exactly("four songs of four codecs joined", vorbis + opus + speex + flac, 2 * fixture_length + speex_length + other_length);
        exactly("two copies of one song joined", vorbis + vorbis, 2 * fixture_length);
        exactly("a tag at both ends", id3_tag(3, 0, frame_3("TIT2", "\x03Titulok")) + vorbis + QByteArray("TAG").leftJustified(id3v1_bytes, '\0'),
                fixture_length);
        exactly("zeros behind the last page", vorbis + QByteArray(long_padding_bytes, '\0'), fixture_length);
        // The end of a file that was cut is a part of a page, which nobody plays.
        const qsizetype last_page = vorbis.lastIndexOf("OggS");
        const auto before_the_last_page = read_sound_length(write_file(vorbis.first(last_page), QStringLiteral("cut.ogg")).toStdString());
        QVERIFY(before_the_last_page && *before_the_last_page > std::chrono::milliseconds() && *before_the_last_page < fixture_length);
        exactly("cut in its last page", vorbis.chopped((vorbis.size() - last_page) / 2), *before_the_last_page);
        exactly("cut in the header of its last page", vorbis.first(last_page + ogg_cut_header_bytes), *before_the_last_page);
        const auto at_least = [](const char* name, const QByteArray& file, std::chrono::milliseconds length) {
            QTest::newRow(name) << file << length << std::chrono::milliseconds::max();
        };
        at_least("the second of two songs overwritten", vorbis + QByteArray(vorbis.size(), 'x'), 2 * fixture_length);
        at_least("the first of two songs overwritten behind its tags",
                 vorbis.first(ogg_tags_end) + QByteArray(vorbis.size() - ogg_tags_end, 'x') + vorbis, 2 * fixture_length);
        at_least("the first page of the second song overwritten",
                 vorbis + QByteArray(ogg_first_page_bytes, 'x') + opus.sliced(ogg_first_page_bytes), 2 * fixture_length);
        at_least("damaged in the middle", damaged_middle(vorbis), fixture_length);
    }

    void adds_up_the_songs_of_an_ogg_file() {
        QFETCH(const QByteArray, file);
        QFETCH(const std::chrono::milliseconds, least);
        QFETCH(const std::chrono::milliseconds, most);
        const auto length = read_sound_length(write_file(file, QStringLiteral("song.ogg")).toStdString());
        QVERIFY(length);
        QVERIFY2(*length >= least && *length <= most, qPrintable(QString::number(length->count())));
    }

    // Both kinds that are read to their end, which can take long: the third file looks like frame headers between its
    // first and its last frames, each of which is tried.
    void a_stop_ends_the_reading_of_the_length() {
        const std::stop_source asked;
        asked.request_stop();
        QVERIFY(!read_sound_length(write_file(mpeg_audio(song_frames), QStringLiteral("song.mp3")).toStdString(), asked.get_token()));
        QVERIFY(!read_sound_length(fixture(QStringLiteral("song.ogg")).toStdString(), asked.get_token()));
        const QByteArray audio = mpeg_audio(song_frames);
        const QString headers = write_file(audio + QByteArray("\xff\xfb\x90\0", 4).repeated(slow_headers) + audio, QStringLiteral("headers.mp3"));
        std::stop_source later;
        const std::jthread stopper([&later] {
            std::this_thread::sleep_for(time_to_stop);
            later.request_stop();
        });
        const auto begin = std::chrono::steady_clock::now();
        QVERIFY(!read_sound_length(headers.toStdString(), later.get_token()));
        QVERIFY(std::chrono::steady_clock::now() - begin < most_time_to_stop);
    }

    // End tags that leave fewer bytes in front of them than the end of another tag has, down to none.
    void survives_end_tags_that_leave_little_data() {
        QTest::addColumn<QByteArray>("tag");
        const QByteArray body(small_picture_bytes, 'x');
        QTest::newRow("ID3v1") << QByteArray("TAG").leftJustified(id3v1_bytes, '\0');
        QTest::newRow("APE") << body + ape_end_claiming(body.size());
        QTest::newRow("Lyrics3, version 1") << "LYRICSBEGIN" + body + "LYRICSEND";
        QTest::newRow("Lyrics3, version 2") << body + lyrics_end_claiming(body.size());
    }

    void survives_end_tags_that_leave_little() {
        QFETCH(const QByteArray, tag);
        // What is left may itself end as a Lyrics3 tag does, or be cut inside that end.
        for (const QByteArray& before : {QByteArray(most_bytes_left, 'x'), QByteArray(most_bytes_left, 'x') + "LYRICS200",
                                         QByteArray(most_bytes_left, 'x') + "LYRICSEND"}) {
            for (qsizetype left = 0; left <= most_bytes_left; ++left) {
                QVERIFY(!read_sound_length(write_file(before.last(left) + tag, QStringLiteral("song.mp3")).toStdString()));
            }
        }
    }

    void reads_the_stated_length_to_the_millisecond() {
        QCOMPARE(read_sound_length(fixture(QStringLiteral("song.flac")).toStdString()), fixture_length);
        QCOMPARE(read_sound_length(fixture(QStringLiteral("song.ogg")).toStdString()), fixture_length);
        QCOMPARE(read_sound_length(fixture(QStringLiteral("song.wma")).toStdString()), other_length);
        QVERIFY(!read_sound_length(fixture(QStringLiteral("no such file")).toStdString()));
    }

    // An editor that cuts without encoding anew leaves the cut's length in the file's header alone, whose version 1 holds
    // 64-bit numbers in other places.
    void reads_the_length_of_either_version_of_an_mp4_header_data() {
        QTest::addColumn<bool>("long_numbers");
        QTest::newRow("version 0") << false;
        QTest::newRow("version 1") << true;
    }

    void reads_the_length_of_either_version_of_an_mp4_header() {
        QFETCH(const bool, long_numbers);
        const QByteArray song = contents(fixture(QStringLiteral("song.m4a")));
        const qsizetype name_at = song.indexOf("mvhd");
        const qsizetype movie_at = song.indexOf("moov");
        QVERIFY(movie_at > 0 && name_at > movie_at);
        const auto number_at = [](const QByteArray& bytes, qsizetype at) { return qFromBigEndian<quint32>(bytes.mid(at, 4).constData()); };
        const quint32 old_bytes = number_at(song, name_at - 4);
        const QByteArray old = song.mid(name_at + 4, old_bytes - mp4_box_header_bytes);
        const quint32 half = number_at(old, mp4_length_at) / 2;
        const QByteArray rest = old.sliced(mp4_length_at + 4);
        const QByteArray ticks = old.mid(mp4_ticks_at, 4);
        // Version and flags, when it was made and changed, the ticks a second, the length in them, and what both versions share.
        const QByteArray header = long_numbers ? QByteArray("\1\0\0\0", 4) + QByteArray(2 * sizeof(quint64), '\0') + ticks + big(0) + big(half) + rest
                                               : old.first(mp4_length_at) + big(half) + rest;
        QByteArray cut = song;
        cut.replace(name_at - 4, old_bytes, box("mvhd", header));
        const auto grown = static_cast<quint32>(cut.size() - song.size());
        cut.replace(movie_at - 4, 4, big(number_at(song, movie_at - 4) + grown));
        const auto whole = read_sound_length(fixture(QStringLiteral("song.m4a")).toStdString());
        const auto length = read_sound_length(write_file(cut, QStringLiteral("cut.m4a")).toStdString());
        QVERIFY(whole && length);
        QVERIFY2(std::chrono::abs(*length - *whole / 2) <= std::chrono::milliseconds(1), qPrintable(QString::number(length->count())));
    }

    // On a full disk TagLib says that it saved, so what a copy holds is read back: what did not get there is told.
    void a_picture_or_a_tag_that_was_not_written_is_told_data() {
        QTest::addColumn<QString>("target");
        for (const char* const target : copy_targets) {
            QTest::newRow(target) << QString::fromLatin1(target);
        }
    }

    void a_picture_or_a_tag_that_was_not_written_is_told() {
        QFETCH(const QString, target);
        const QString source = write_file(flac_with_picture(picture_bytes), QStringLiteral("covered.flac"));
        const QString output = m_directory.filePath(QStringLiteral("full.") + QFileInfo(target).suffix());
        make_bare_copy(target, output);
        const qint64 bare = QFileInfo(output).size();
        const Copied pictures = [&] {
            const FileSizeLimit half_the_picture(static_cast<rlim_t>(bare + (picture_bytes / 2)));
            return copy_pictures(source.toStdString(), output.toStdString());
        }();
        QCOMPARE(pictures, Copied::failed);
        make_bare_copy(target, output);
        const Copied tags = [&] {
            const FileSizeLimit nothing(0);
            return copy_missing_tags(source.toStdString(), output.toStdString());
        }();
        QCOMPARE(tags, Copied::failed);
        // With room both go in.
        QCOMPARE(copy_pictures(source.toStdString(), output.toStdString()), Copied::copied);
        QCOMPARE(copy_missing_tags(source.toStdString(), output.toStdString()), Copied::copied);
    }

    // Left out, as TagLib reads no title there: an ID3v2.3 extended header, whose
    // size TagLib takes to include its own four bytes as 2.4's does, and a 2.4 frame made safe by itself.
    void reads_id3_variants_data() {
        QTest::addColumn<QByteArray>("tag");
        const QByteArray utf16 = QByteArray("\x01\xff\xfe", 3) + QByteArray("\x61\x01\x62\x00", 4);
        const QByteArray utf16_big = QByteArray("\x01\xfe\xff", 3) + QByteArray("\x01\x61\x00\x62", 4);
        const QByteArray utf16_no_mark = QByteArray("\x02", 1) + QByteArray("\x01\x61\x00\x62", 4);
        const QByteArray utf8 = QByteArray("\x03") + QByteArray("\xc5\xa1" "b");
        QTest::newRow("2.3, UTF-16") << id3_tag(3, 0, frame_3("TIT2", utf16));
        QTest::newRow("2.3, UTF-16, two zeros at its end")
            << id3_tag(3, 0, frame_3("TIT2", utf16 + QByteArray(2, '\0')));
        QTest::newRow("2.3, UTF-16 big") << id3_tag(3, 0, frame_3("TIT2", utf16_big));
        QTest::newRow("2.4, UTF-16 without a mark") << id3_tag(4, 0, frame_3("TIT2", utf16_no_mark));
        QTest::newRow("2.4, UTF-8") << id3_tag(4, 0, frame_3("TIT2", utf8));
        QTest::newRow("2.2, UTF-16") << id3_tag(2, 0, QByteArray("TT2") + QByteArray("\0\0\x07", 3) + utf16);
        QTest::newRow("2.3, after a picture")
            << id3_tag(3, 0, frame_3("APIC", QByteArray(picture_bytes, 'x')) + frame_3("TIT2", utf16));
        QTest::newRow("2.3, padded") << id3_tag(3, 0, frame_3("TIT2", utf16) + QByteArray(padding_bytes, '\0'));
        QTest::newRow("2.4, extended header")
            << id3_tag(4, extended_header, syncsafe(extended_header_bytes) + QByteArray("\x01\0", 2) + frame_3("TIT2", utf16));
        QByteArray unsync = frame_3("TIT2", utf16);
        unsync.replace(QByteArray("\xff\xfe"), QByteArray("\xff\x00\xfe", 3));
        QTest::newRow("2.3, made safe") << id3_tag(3, made_safe, unsync);
        QTest::newRow("2.4, with its length") << id3_tag(
            4, 0, frame_3("TIT2", syncsafe(4) + utf8, QByteArray("\0\x01", 2)));
    }

    void reads_id3_variants() {
        QFETCH(const QByteArray, tag);
        QCOMPARE(written(tag + mpeg_audio()).title, QStringLiteral("šb"));
    }

    void leaves_out_compressed_frames() {
        QVERIFY(written(id3_tag(3, 0, frame_3("TIT2", "\x03text", QByteArray("\0\x80", 2)) +
                                          frame_3("TRCK", "\x03" "7")) + mpeg_audio())
                    .title.isEmpty());
    }

    void fills_up_from_the_tag_at_the_end() {
        QByteArray old("TAG");
        old += QByteArray("Old title").leftJustified(old_title_bytes, '\0') + QByteArray(old_other_bytes, '\0') + '\0' + '\x09' + '\0';
        QCOMPARE(old.size(), id3v1_bytes);
        const AudioTags tags = written(mpeg_audio() + old);
        QCOMPARE(tags.title, QStringLiteral("Old title"));
        QCOMPARE(tags.track, 9);
    }

    // The title in ID3v2, the track only in the ID3v1 tag behind the audio.
    void takes_the_track_of_the_tag_at_the_end_behind_a_tag_in_front() {
        QByteArray old("TAG");
        old += QByteArray(old_title_bytes, '\0') + QByteArray(old_other_bytes, '\0') + '\0' + '\x09' + '\0';
        QCOMPARE(old.size(), id3v1_bytes);
        const AudioTags tags = written(id3_tag(3, 0, frame_3("TIT2", "\x03Titulok")) + mpeg_audio() + old);
        QCOMPARE(tags.title, QStringLiteral("Titulok"));
        QCOMPARE(tags.track, 9);
    }

    void takes_no_broken_number_data() {
        QTest::addColumn<QByteArray>("text");
        for (const char* text : {"", "0", "-1", "x", "3x", "99999999999", "/5"}) {
            QTest::newRow(text) << QByteArray(text);
        }
    }

    void takes_no_broken_number() {
        QFETCH(const QByteArray, text);
        QCOMPARE(written(id3_tag(3, 0, frame_3("TIT2", "\x03x") + frame_3("TRCK", "\x03" + text)) + mpeg_audio()).track, 0);
    }

    // Every cut and many changed bytes: no crash, no endless reading, whatever is made of it.
    void survives_damage_data() {
        QTest::addColumn<QString>("name");
        for (const char* name : {"cbr.mp3", "vbr.mp3", "song.flac", "song.ogg", "song.opus", "song.m4a", "song.wma", "song.aiff",
                                 "song.wv", "alac.m4a", "song.aac", "song.wav", "id3.wav", "song.oga", "speex.ogg", "song.mp2"}) {
            QTest::newRow(name) << QString::fromLatin1(name);
        }
    }

    void survives_damage() {
        QFETCH(const QString, name);
        const QByteArray whole = contents(fixture(name));
        // The undamaged file reads, so that the rounds below run the readers rather than one that gives up at once.
        QVERIFY(read_audio_tags(write_file(whole).toStdString()).has_value());
        const bool is_ogg = whole.startsWith("OggS");
        for_each_damage(whole, [this, &name, is_ogg](const QByteArray& damaged) {
            static_cast<void>(written(damaged));
            // By its name too, as the contents of a short cut tell no format.
            static_cast<void>(read_sound_length(write_file(damaged, name).toStdString()));
            if (is_ogg) {
                static_cast<void>(read_sound_length(write_file(with_true_checksums(damaged), name).toStdString()));
            }
        });
    }

    // The same damage, its pictures copied into a converted file (copy_pictures reads the source with no walk and the
    // pictures whole, and writes what it found): no crash, whatever is made of it.
    void copies_the_pictures_of_damaged_files_data() {
        survives_damage_data();
    }

    void copies_the_pictures_of_damaged_files() {
        QFETCH(const QString, name);
        std::size_t copies = 0;
        for_each_damage(contents(fixture(name)), [this, &copies](const QByteArray& damaged) {
            static_cast<void>(copy_pictures_into(write_file(damaged), copy_targets.at(copies++ % copy_targets.size())));
        });
    }

    // A size that is far more than the file holds, in a tag, a block or a box: no allocation of that size, no wait.
    void survives_claims_of_gigabytes_data() {
        QTest::addColumn<QByteArray>("file");
        QTest::addColumn<QString>("ending");
        constexpr quint32 four_gigabytes = 0xffffffff;
        const QByteArray text = "\x03Titulok";
        QTest::newRow("ID3 frame") << id3_tag(3, 0, QByteArray("APIC") + big(four_gigabytes) + QByteArray(2, '\0') + text) + mpeg_audio() << "mp3";
        QTest::newRow("ID3 frame after a title")
            << id3_tag(3, 0, frame_3("TIT2", text) + QByteArray("APIC") + big(four_gigabytes - 1) + QByteArray(2, '\0') + QByteArray(small_picture_bytes, 'x')) + mpeg_audio()
            << "mp3";
        QTest::newRow("ID3 tag") << QByteArray("ID3\x03\0\0\x7f\x7f\x7f\x7f") + mpeg_audio() << "mp3";
        QTest::newRow("MP4 box") << box("ftyp", "M4A ").replace(0, 4, big(four_gigabytes)) + mp4_with_cover(small_picture_bytes, true) << "m4a";
        QByteArray flac = flac_with_picture(small_picture_bytes);
        flac.replace(flac_marker_bytes + flac_block_header_bytes + flac_streaminfo_bytes + 1, flac_length_bytes, QByteArray(3, '\xff'));
        QTest::newRow("FLAC block") << flac << "flac";
    }

    void survives_claims_of_gigabytes() {
        QFETCH(const QByteArray, file);
        QFETCH(const QString, ending);
        const qint64 before = bytes_read_so_far();
        QVERIFY2(before >= 0, "the kernel's read count (/proc/self/io) is not readable");
        static_cast<void>(read_audio_tags(write_file(file, QStringLiteral("claim.") + ending).toStdString()));
        QVERIFY(bytes_read_so_far() - before < most_bytes_for_a_title);
    }

    void copies_the_pictures_of_claims_of_gigabytes_data() {
        survives_claims_of_gigabytes_data();
    }

    void copies_the_pictures_of_claims_of_gigabytes() {
        QFETCH(const QByteArray, file);
        QFETCH(const QString, ending);
        const qint64 before = bytes_read_so_far();
        QVERIFY2(before >= 0, "the kernel's read count (/proc/self/io) is not readable");
        const QString source = write_file(file, QStringLiteral("claim.") + ending);
        for (const char* target : copy_targets) {
            static_cast<void>(copy_pictures_into(source, target));
        }
        // The file is small, whatever its sizes claim: no read of what is not there.
        QVERIFY(bytes_read_so_far() - before < most_bytes_for_a_title * static_cast<qint64>(copy_targets.size()));
    }

    // A read that fails past an offset inside a tag above 64 KiB (a stick pulled while its tags are read, a file cut
    // meanwhile) comes back empty: the walk takes that as "no frame follows", and does not look at a byte of nothing.
    void survives_a_read_that_fails_inside_a_big_tag() {
        // The first frame is a picture, so the tag above 64 KiB is walked; the cut lands inside that frame's data,
        // behind its header, where the walk looks for what follows the frame.
        constexpr qsizetype picture_of_the_walked_tag = 70'000;
        constexpr qsizetype cut_behind_the_first_frames_header = 20;
        constexpr int rounds = 200;
        const QByteArray file = id3_tag(3, 0, frame_3("APIC", picture_data(picture_of_the_walked_tag)) +
                                              frame_3("TIT2", "\x03Titulok")) +
                                 mpeg_audio();
        const QString path = write_file(file, QStringLiteral("pulled.mp3"));
        const std::jthread cutter([&path, whole = file.size()](const std::stop_token& ended) {
            while (!ended.stop_requested()) {
                QFile::resize(path, cut_behind_the_first_frames_header);
                QFile::resize(path, whole);
            }
        });
        for (int round = 0; round < rounds; ++round) {
            const auto tags = read_audio_tags(path.toStdString());
            // A sanitizer check above all; still, nothing but the whole file's tags or none at all comes back.
            QVERIFY(!tags || tags->title.isEmpty() || tags->title == QStringLiteral("Titulok"));
        }
    }

    // The format is told by the contents first, so a file under the wrong ending is read all the same.
    void reads_a_file_under_the_wrong_ending_data() {
        QTest::addColumn<QString>("fixture_name");
        QTest::addColumn<QString>("ending");
        QTest::addColumn<AudioFormat>("format");
        QTest::newRow("M4A as mp3") << "song.m4a" << "mp3" << AudioFormat::aac;
        QTest::newRow("FLAC as mp3") << "song.flac" << "mp3" << AudioFormat::flac;
        QTest::newRow("WMA as mp3") << "song.wma" << "mp3" << AudioFormat::wma;
        QTest::newRow("AIFF as mp3") << "song.aiff" << "mp3" << AudioFormat::aiff;
        QTest::newRow("MP3 as flac") << "cbr.mp3" << "flac" << AudioFormat::mp3;
        QTest::newRow("Ogg as wma") << "song.ogg" << "wma" << AudioFormat::ogg_vorbis;
        QTest::newRow("Opus as m4a") << "song.opus" << "m4a" << AudioFormat::opus;
    }

    void reads_a_file_under_the_wrong_ending() {
        QFETCH(const QString, fixture_name);
        QFETCH(const QString, ending);
        QFETCH(const AudioFormat, format);
        const auto tags = read_audio_tags(write_file(contents(fixture(fixture_name)), QStringLiteral("named.") + ending).toStdString());
        QVERIFY(tags);
        QCOMPARE(tags->title, QStringLiteral("Prší, prší"));
        QCOMPARE(tags->format, format);
    }

    // Bytes in a WAV file that look like four frames of MP3 make TagLib's check of the contents answer MPEG; the ending
    // is believed then.
    void believes_the_ending_where_the_contents_look_like_mpeg() {
        QByteArray song = contents(fixture(QStringLiteral("song.wav")));
        song.replace(wav_data_start, mpeg_audio().size(), mpeg_audio());
        const auto tags = read_audio_tags(write_file(song, QStringLiteral("looks.wav")).toStdString());
        QVERIFY(tags);
        QCOMPARE(tags->length, std::chrono::seconds(1));
    }

    // An MP3 file cut after its tag has no frame to tell it by, but its ending does.
    void reads_the_tag_of_an_mp3_without_audio() {
        const QByteArray tag = id3_tag(3, 0, frame_3("TIT2", "\x03Titulok"));
        const auto tags = read_audio_tags(write_file(tag, QStringLiteral("cut.mp3")).toStdString());
        QVERIFY(tags);
        QCOMPARE(tags->title, QStringLiteral("Titulok"));
        QCOMPARE(tags->format, AudioFormat::mp3);
    }

    // MPEG layer I is told by its frames, whatever the ending says: none of the list's formats.
    void names_no_format_for_mpeg_layer_1() {
        const QByteArray file = id3_tag(3, 0, frame_3("TIT2", "\x03Titulok")) + mpeg_layer_1_audio();
        const auto tags = read_audio_tags(write_file(file, QStringLiteral("old.mp3")).toStdString());
        QVERIFY(tags);
        QCOMPARE(tags->title, QStringLiteral("Titulok"));
        QCOMPARE(tags->format, AudioFormat::unknown);
    }

    // Every format has a name but `unknown`, and no two the same.
    void names_every_format() {
        constexpr std::array formats{AudioFormat::mp3,  AudioFormat::mp2,      AudioFormat::aac,        AudioFormat::alac,
                                     AudioFormat::flac, AudioFormat::ogg_vorbis, AudioFormat::opus,     AudioFormat::speex,
                                     AudioFormat::wma,  AudioFormat::wav,      AudioFormat::aiff,       AudioFormat::ape,
                                     AudioFormat::musepack, AudioFormat::wavpack};
        QSet<QString> names;
        for (const AudioFormat format : formats) {
            const QString name = tidystick::audio_format_name(format);
            QVERIFY(!name.isEmpty());
            names.insert(name);
        }
        QCOMPARE(names.size(), static_cast<qsizetype>(formats.size()));
        QVERIFY(tidystick::audio_format_name(AudioFormat::unknown).isEmpty());
    }

    void reads_no_other_file() {
        QVERIFY(!read_audio_tags(fixture(QStringLiteral("missing")).toStdString()));
        QVERIFY(!read_audio_tags(fixture(QString()).toStdString()));
        QVERIFY(!read_audio_tags("/dev/zero"));
    }

    void knows_audio_names() {
        QVERIFY(tidystick::is_audio_name(QStringLiteral("a.b.MP3")));
        QVERIFY(tidystick::is_audio_name(QStringLiteral("x.wma")));
        QVERIFY(!tidystick::is_audio_name(QStringLiteral("mp3")));
        QVERIFY(!tidystick::is_audio_name(QStringLiteral("x.mp3.txt")));
        // A name that only starts with a dot has no ending, as in the drive report.
        QVERIFY(!tidystick::is_audio_name(QStringLiteral(".mp3")));
        QVERIFY(tidystick::is_audio_name(QStringLiteral("..mp3")));
        // ALAC is a codec of an M4A file, not an ending of one.
        QVERIFY(!tidystick::is_audio_name(QStringLiteral("x.alac")));
    }

private:
    // The file has no ending unless given one, so that TagLib tells its format by its contents.
    QString write_file(const QByteArray& bytes, const QString& name = QStringLiteral("file")) {
        const QString path = m_directory.filePath(name);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size()) {
            qFatal("no file");
        }
        file.close();
        return path;
    }

    // Every cut of a file and many changed bytes of it, each given to `action`.
    template <typename Action>
    static void for_each_damage(const QByteArray& whole, const Action& action) {
        constexpr qsizetype cut_step = 37;
        constexpr int rounds = 300;
        constexpr int changes = 6;
        constexpr qsizetype head = 3000;
        for (qsizetype size = 0; size < whole.size(); size += cut_step) {
            action(whole.first(size));
        }
        std::mt19937 random(seed); // NOLINT(bugprone-random-generator-seed): the same damage each run
        for (int round = 0; round < rounds; ++round) {
            QByteArray damaged = whole;
            for (int change = 0; change < changes; ++change) {
                damaged[static_cast<qsizetype>(random()) % std::min(head, whole.size())] = static_cast<char>(random());
            }
            action(damaged);
        }
    }

    // The target of a data row, from its name alone, so that one row run by itself meets the format it meets in the whole
    // run (FNV-1a over the name); the rows of a test spread over the formats.
    static const char* copy_target_of_the_row() {
        constexpr std::uint64_t fnv_offset = 14695981039346656037ULL;
        constexpr std::uint64_t fnv_prime = 1099511628211ULL;
        std::uint64_t hash = fnv_offset;
        for (const char letter : std::string_view(QTest::currentDataTag())) {
            hash = (hash ^ static_cast<unsigned char>(letter)) * fnv_prime;
        }
        return copy_targets.at(hash % copy_targets.size());
    }

    struct Copy {
        Copied answer = Copied::failed;
        qsizetype picture_bytes = 0;
    };

    // copy_pictures into a fresh copy of the fixture `target`, as a conversion does into its output: it must return,
    // leave a copy that reads, and say `copied` where a picture is in it. A damaged source has no pictures worth the
    // name, so which answer it is, is the caller's to ask.
    Copy copy_pictures_into(const QString& source, const char* target) {
        const QString ending = QFileInfo(QString::fromLatin1(target)).suffix();
        const QString output = m_directory.filePath(QStringLiteral("copy.") + ending);
        QFile::remove(output);
        Copy copy;
        [&] {
            QVERIFY(QFile::copy(fixture(QString::fromLatin1(target)), output));
            copy.answer = copy_pictures(source.toStdString(), output.toStdString());
            QVERIFY2(read_audio_tags(output.toStdString()), target);
            copy.picture_bytes = picture_bytes_in(output);
            QCOMPARE(copy.picture_bytes > 0, copy.answer == Copied::copied);
        }();
        copy_tags_into_a_bare_copy(source, target, output);
        return copy;
    }

    // The tags of the same source into a copy that has none: whatever they are, they arrive or are left out, and never cost
    // the song.
    static void copy_tags_into_a_bare_copy(const QString& source, const char* target, const QString& output) {
        make_bare_copy(QString::fromLatin1(target), output);
        QVERIFY2(copy_missing_tags(source.toStdString(), output.toStdString()) != Copied::failed, target);
        QVERIFY2(read_audio_tags(output.toStdString()), target);
    }

    // The fixture `target` without its tags.
    static void make_bare_copy(const QString& target, const QString& output) {
        QFile::remove(output);
        QVERIFY(QFile::copy(fixture(target), output));
        TagLib::FileRef bare(QFile::encodeName(output).constData(), false);
        bare.setProperties(TagLib::PropertyMap());
        QVERIFY(bare.save());
    }

    AudioTags written(const QByteArray& bytes) {
        return read_audio_tags(write_file(bytes).toStdString()).value_or(AudioTags{});
    }

    QTemporaryDir m_directory;
};

} // namespace

QTEST_GUILESS_MAIN(AudioTagsTest)
#include "audio_tags_test.moc"
