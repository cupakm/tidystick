// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "leftover_copy.h"

#include "copy_folders.h"
#include "error.h"
#include "open_file.h"
#include "pull_safe.h"
#include "set_order.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace tidystick {
namespace {

namespace fs = std::filesystem;

using Bytes = std::span<const unsigned char>;

// Of a cluster this much is compared, or all of a smaller one. Reads past the system's memory ask for whole blocks of the
// drive, which has 512 or 4096 bytes in one.
constexpr std::size_t head_bytes = 4096;
// In a file that may have come after the leftover copy, no clusters further apart than this are left out; in an older one
// at least this lies between two that are read.
constexpr std::uintmax_t widest_step = std::uintmax_t{1} << 20U;
// Two files written at once can take turns on its clusters, so a step is a part of its length.
constexpr std::uintmax_t steps_in_its_length = 4;
// Drives keep local times, and the systems that write to one may be in time zones from UTC-12 to UTC+14.
constexpr std::int64_t farthest_time_zones = std::int64_t{26} * 60 * 60;
// Its last cluster is known by fewer bytes only when they can tell something.
constexpr std::size_t fewest_telling_bytes = 16;

// FNV-1a (Fowler, Noll, Vo): it goes byte by byte, so the hash of a beginning comes on the way.
constexpr std::uint64_t hash_start = 14695981039346656037U;
constexpr std::uint64_t hash_prime = 1099511628211U;

std::uint64_t hash_on(std::uint64_t hash, unsigned char byte) {
    return (hash ^ byte) * hash_prime;
}

std::uint64_t hash_of(Bytes bytes) {
    std::uint64_t hash = hash_start;
    for (const unsigned char byte : bytes) {
        hash = hash_on(hash, byte);
    }
    return hash;
}

bool is_uniform(Bytes bytes) {
    return std::ranges::adjacent_find(bytes, std::ranges::not_equal_to()) == bytes.end();
}

// A folder's clusters hold slots of 32 bytes, and nothing but zeros behind the last (fatgen103; exFAT specification, 6 and 7).
constexpr std::size_t slot_bytes = 32;

template <typename IsSlot>
bool holds_slots(Bytes head, IsSlot is_slot) {
    std::size_t filled = 0;
    while ((filled + 1) * slot_bytes <= head.size() && head[filled * slot_bytes] != 0) {
        if (!is_slot(head.subspan(filled * slot_bytes, slot_bytes))) {
            return false;
        }
        ++filled;
    }
    return filled > 0 && std::ranges::all_of(head.subspan(filled * slot_bytes), [](unsigned char byte) { return byte == 0; });
}

bool is_exfat_slot(Bytes slot) {
    // A file, its stream and its name, in use and deleted.
    constexpr unsigned char in_use = 0x80;
    constexpr unsigned char file = 0x05;
    constexpr unsigned char stream = 0x40;
    constexpr unsigned char name = 0x41;
    constexpr unsigned char fewest_secondary = 2;
    constexpr unsigned char most_secondary = 18;
    constexpr unsigned char stream_flags = 0x03;
    switch (slot[0] & static_cast<unsigned char>(~in_use)) {
    case file:
        return slot[1] >= fewest_secondary && slot[1] <= most_secondary;
    case stream:
        return (slot[1] & static_cast<unsigned char>(~stream_flags)) == 0;
    case name:
        return slot[1] == 0;
    default:
        return false;
    }
}

bool is_fat_slot(Bytes slot) {
    constexpr std::size_t attributes_at = 11;
    constexpr std::size_t type_at = 12;
    constexpr std::size_t cluster_at = 26;
    constexpr unsigned char long_name = 0x0f;
    constexpr unsigned char no_attribute = 0xc0;
    constexpr unsigned char first_printable = 0x20;
    constexpr unsigned char escaped = 0x05;
    if (slot[attributes_at] == long_name) {
        return slot[type_at] == 0 && slot[cluster_at] == 0 && slot[cluster_at + 1] == 0;
    }
    return (slot[attributes_at] & no_attribute) == 0 && (slot[0] >= first_printable || slot[0] == escaped) &&
           std::ranges::all_of(slot.subspan(1, attributes_at - 1), [](unsigned char letter) { return letter >= first_printable; });
}

// Where fewer bytes than a slot can be read: a folder begins with a file, in use or deleted, and on FAT with itself.
bool begins_like_a_folder(Bytes head, bool fat) {
    constexpr unsigned char exfat_file = 0x85;
    constexpr unsigned char deleted_exfat_file = 0x05;
    return fat ? head[0] == '.' : head[0] == exfat_file || head[0] == deleted_exfat_file;
}

// Our own folders begin with their mark, and what is left of a removed one can still be read: that is worth nothing.
bool begins_with_our_mark(Bytes head, bool fat) {
    // Before the name are on exFAT the slots of the file and its stream, on FAT those of the folder itself and its parent.
    constexpr std::size_t name_from = 2 * slot_bytes;
    constexpr std::size_t exfat_letters_from = 2;
    constexpr std::size_t exfat_letter_bytes = 2;
    if (head.size() < name_from + slot_bytes) {
        return false;
    }
    const Bytes slot = head.subspan(name_from, slot_bytes);
    // FAT keeps no dot: a name of fewer than eight letters has a space there.
    std::string mark = folder_mark;
    if (fat) {
        std::ranges::replace(mark, '.', ' ');
    }
    // A name removed on FAT has lost its first letter.
    for (std::size_t letter = 1; letter < mark.size(); ++letter) {
        if (slot[fat ? letter : exfat_letters_from + letter * exfat_letter_bytes] != static_cast<unsigned char>(mark[letter])) {
            return false;
        }
    }
    return true;
}

// Bytes at an address that a read past the system's memory can take.
struct Free {
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc, cppcoreguidelines-owning-memory): of aligned_alloc
    void operator()(void* memory) const { std::free(memory); }
};
using AlignedBytes = std::unique_ptr<unsigned char, Free>;

AlignedBytes aligned_bytes() {
    AlignedBytes bytes(static_cast<unsigned char*>(std::aligned_alloc(head_bytes, head_bytes)));
    if (!bytes) {
        throw std::bad_alloc();
    }
    return bytes;
}

// What is there of `count` bytes; fewer at the file's end.
Bytes read_at(const OpenFile& file, std::uintmax_t from, const AlignedBytes& into, std::size_t count) {
    ssize_t found = pread(file.get(), into.get(), count, static_cast<off_t>(from));
    while (found < 0 && errno == EINTR) {
        found = pread(file.get(), into.get(), count, static_cast<off_t>(from));
    }
    if (found < 0) {
        throw last_error("read");
    }
    return {into.get(), static_cast<std::size_t>(found)};
}

struct statx dates_of(const fs::path& path) {
    struct statx status{};
    if (statx(AT_FDCWD, path.c_str(), AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS | STATX_BTIME, &status) != 0) {
        throw last_error("stat");
    }
    return status;
}

// Whether it may have come onto the drive since then, by the system that wrote it.
bool is_newer(const struct statx& dates, std::int64_t since) {
    const std::int64_t made = (dates.stx_mask & STATX_BTIME) != 0 ? dates.stx_btime.tv_sec : 0;
    return made < earliest_told_time || made >= since || dates.stx_mtime.tv_sec >= since;
}

OpenFile opened_to_read(const fs::path& path) {
    OpenFile file(path, O_RDONLY | O_NONBLOCK); // NOLINT(hicpp-signed-bitwise): the flags of open
    if (!file.is_open()) {
        throw last_error("open");
    }
    return file;
}

// What of the leftover copy decides how files are compared with it.
struct Leftover {
    std::uintmax_t size = 0;
    std::int64_t made = 0;
    // What was made since then may have come after it.
    std::int64_t newer_from = 0;
    std::uintmax_t cluster = 0;
    bool is_fat = false;
};

// Looks for files on its clusters: first the files are added, then its clusters, then they are compared.
class ClusterSearch {
public:
    ClusterSearch(const Leftover& leftover, const std::stop_token& stop)
        : m_leftover(leftover), m_stop(stop), m_whole_head(std::min<std::uintmax_t>(leftover.cluster, head_bytes)),
          m_short_head(bytes_in_last_cluster(leftover) < m_whole_head ? bytes_in_last_cluster(leftover) : 0),
          m_reads_last(m_short_head > 0 && (!leftover.is_fat || leftover.size <= leftover.cluster)), m_tails(m_whole_head + 1) {}

    // Reads its last cluster, which may hold fewer bytes: they are compared with as many of each of the leftover copy's.
    void add_file(int entry, fs::path path, std::uintmax_t size, UnfinishedCopy& found) {
        stop_if_asked(m_stop);
        File file{.entry = entry, .path = std::move(path), .clusters = clusters_of(size, m_leftover.cluster)};
        const struct statx dates = dates_of(file.path);
        const bool newer = is_newer(dates, m_leftover.newer_from) || size == m_leftover.size;
        file.newer_by_its_dates = is_newer(dates, m_leftover.made);
        file.step = step_in(newer);
        file.last_tells = m_reads_last && (newer || m_short_head >= fewest_telling_bytes);
        try {
            const OpenFile open = opened_to_read(file.path);
            if (m_leftover.is_fat) {
                file.first_hash = hash_of(read_at(open, 0, m_memory, m_whole_head));
            }
            const Bytes tail = read_at(open, (file.clusters - 1) * m_leftover.cluster, m_memory, m_whole_head);
            file.tail = tail.size();
            file.tail_hash = hash_of(tail);
            file.tail_start_hash = hash_of(tail.first(std::min(m_short_head, tail.size())));
            file.tail_is_uniform = is_uniform(tail);
        } catch (const std::system_error&) {
            // Whether it lies there cannot be told; an old one of another size does not.
            if (newer) {
                found.sharers.push_back(entry);
                found.unreadable.push_back(entry);
            }
            return;
        }
        m_tails[file.tail] = true;
        m_files.push_back(std::move(file));
    }

    // Gives back the hash of what was read of it.
    std::uint64_t add_own_cluster(Bytes head) {
        stop_if_asked(m_stop);
        std::uint64_t hash = hash_start;
        for (std::size_t at = 0; at < head.size(); ++at) {
            hash = hash_on(hash, head[at]);
            if (m_tails[at + 1] && at + 1 < m_whole_head) {
                m_starts.emplace(at + 1, hash);
            }
        }
        if (head.size() < m_whole_head) {
            m_last_hash = hash;
        }
        const bool uniform = is_uniform(head);
        const bool all_slots = head.size() < slot_bytes ? begins_like_a_folder(head, m_leftover.is_fat)
                                                        : holds_slots(head, m_leftover.is_fat ? is_fat_slot : is_exfat_slot);
        m_heads.push_back({.hash = hash,
                           .uniform = uniform,
                           .like_a_folder = all_slots && !begins_with_our_mark(head, m_leftover.is_fat),
                           .zeros = uniform && head[0] == 0});
        return hash;
    }

    void compare(UnfinishedCopy& found) {
        // Clusters of one byte over and over are on every other drive: they tell only where there is nothing else to go by.
        m_uniform_tells = m_leftover.is_fat || std::ranges::all_of(m_heads, &Head::uniform);
        for (const Head& head : m_heads) {
            if (m_uniform_tells || !head.uniform) {
                m_telling.insert(head.hash);
            }
        }
        // On FAT one cluster counts, and a file that begins with its bytes is most likely the one that has it: of the others only
        // those that came after it by their dates are read, as one of them may hold the same song.
        const bool found_its_file = m_leftover.is_fat && !m_heads.front().uniform &&
                                    std::ranges::any_of(m_files, [this](const File& file) { return m_telling.contains(file.first_hash); });
        for (const File& file : m_files) {
            bool shares = tail_lies_there(file) || (m_leftover.is_fat && lies_there(file.first_hash));
            try {
                shares = shares || ((!found_its_file || file.newer_by_its_dates) && cluster_lies_there(file));
            } catch (const std::system_error&) {
                found.unreadable.push_back(file.entry);
                shares = true;
            }
            if (shares) {
                found.sharers.push_back(file.entry);
            }
        }
    }

    // Entries of a folder that are no file's bytes; after compare().
    [[nodiscard]] bool holds_a_folder() const {
        return std::ranges::any_of(m_heads, [this](const Head& head) { return head.like_a_folder && !m_held.contains(head.hash); });
    }
    [[nodiscard]] bool holds_zeros() const { return std::ranges::any_of(m_heads, &Head::zeros); }

private:
    struct File {
        int entry = no_entry;
        fs::path path;
        std::uintmax_t clusters = 0;
        std::uintmax_t step = 1;
        // Whether the few bytes of the leftover copy's last cluster are compared with the beginnings of its clusters.
        bool last_tells = false;
        bool newer_by_its_dates = false;
        // On FAT only.
        std::uint64_t first_hash = 0;
        std::size_t tail = 0;
        std::uint64_t tail_hash = 0;
        std::uint64_t tail_start_hash = 0;
        bool tail_is_uniform = false;
    };
    struct Head {
        std::uint64_t hash = 0;
        bool uniform = false;
        bool like_a_folder = false;
        bool zeros = false;
    };

    // Only the bytes up to its end can be read.
    [[nodiscard]] static std::size_t bytes_in_last_cluster(const Leftover& leftover) {
        return static_cast<std::size_t>((leftover.size - 1) % leftover.cluster + 1);
    }

    // In clusters.
    [[nodiscard]] std::uintmax_t step_in(bool newer) const {
        if (m_leftover.is_fat && newer) {
            return 1;
        }
        const std::uintmax_t bytes = newer ? std::min(widest_step, m_leftover.size / steps_in_its_length)
                                           : std::max(widest_step, m_leftover.size);
        return std::max<std::uintmax_t>(bytes / m_leftover.cluster, 1);
    }

    bool lies_there(std::uint64_t hash) {
        if (!m_telling.contains(hash)) {
            return false;
        }
        m_held.insert(hash);
        return true;
    }

    bool tail_lies_there(const File& file) {
        const bool all_of_it = file.tail == m_whole_head
                                   ? lies_there(file.tail_hash)
                                   : (m_uniform_tells || !file.tail_is_uniform) && m_starts.contains({file.tail, file.tail_hash});
        return all_of_it || (file.last_tells && file.tail >= m_short_head && file.tail_start_hash == m_last_hash);
    }

    bool cluster_lies_there(const File& file) {
        const OpenFile open = opened_to_read(file.path);
        if (file.step > 1) {
            // What lies between is not read ahead.
            static_cast<void>(posix_fadvise(open.get(), 0, 0, POSIX_FADV_RANDOM));
        }
        for (std::uintmax_t cluster = 0; cluster + 1 < file.clusters; cluster += file.step) {
            stop_if_asked(m_stop);
            const Bytes head = read_at(open, cluster * m_leftover.cluster, m_memory, m_whole_head);
            if (lies_there(hash_of(head)) ||
                (file.last_tells && head.size() >= m_short_head && hash_of(head.first(m_short_head)) == m_last_hash)) {
                return true;
            }
        }
        return false;
    }

    Leftover m_leftover;
    const std::stop_token& m_stop;
    std::size_t m_whole_head;
    // Of its last cluster, when that is less than the head of a cluster; and whether that cluster is read.
    std::size_t m_short_head;
    bool m_reads_last;
    AlignedBytes m_memory = aligned_bytes();
    std::vector<File> m_files;
    // The lengths that files' last clusters have, and the hashes of the beginnings of its own clusters at those lengths.
    std::vector<bool> m_tails;
    std::set<std::pair<std::size_t, std::uint64_t>> m_starts;
    std::vector<Head> m_heads;
    std::uint64_t m_last_hash = 0;
    bool m_uniform_tells = false;
    std::unordered_set<std::uint64_t> m_telling;
    // Of its clusters, those found in files.
    std::set<std::uint64_t> m_held;
};

} // namespace

LeftoverCopy::LeftoverCopy(const fs::path& root) : m_root(root), m_path(root / unfinished_copy), m_is_fat(is_fat(root)) {
    const struct statx status = dates_of(m_path);
    m_size = status.stx_size;
    if ((status.stx_mask & STATX_BTIME) != 0) {
        // It got the song's date once it was whole. One that is not whole became no song, and nothing came to its clusters: the
        // files written just before it need not all be read.
        const bool was_whole = status.stx_mtime.tv_sec < status.stx_btime.tv_sec - time_step;
        m_made = status.stx_btime.tv_sec - time_step;
        m_newer_from = m_made - (was_whole ? farthest_time_zones : 0);
    }
    struct statvfs system{};
    if (statvfs(root.c_str(), &system) != 0) {
        throw last_error("statvfs");
    }
    m_cluster = system.f_frsize;
}

// The first bytes of each of its clusters as they are on the drive, not as the system remembers them. On FAT its first
// cluster only: the others are found through a chain that another file's removal may have cut, and following a cut one
// turns the drive read-only. The first is all that counts there: from it on its removal frees what the chain leads to.
template <typename Use>
void LeftoverCopy::each_head(Use use) const {
    // NOLINTNEXTLINE(hicpp-signed-bitwise): the flags of open
    const OpenFile file(m_path, O_RDONLY | O_DIRECT);
    if (!file.is_open() || syncfs(file.get()) != 0) {
        throw last_error("open");
    }
    const AlignedBytes memory = aligned_bytes();
    const std::size_t count = std::min<std::uintmax_t>(m_cluster, head_bytes);
    for (std::uintmax_t from = 0; from < (m_is_fat ? 1 : m_size); from += m_cluster) {
        use(read_at(file, from, memory, count));
    }
}

bool LeftoverCopy::has_newer_empty_folder(const DriveContents& contents) const {
    std::vector<bool> filled(contents.entries.size());
    for (std::size_t entry = 1; entry < contents.entries.size(); ++entry) {
        filled[static_cast<std::size_t>(contents.entries[entry].parent)] = true;
    }
    for (std::size_t entry = 1; entry < contents.entries.size(); ++entry) {
        if (contents.entries[entry].folder && !contents.entries[entry].other_drive && !filled[entry]) {
            if (is_newer(dates_of(m_root / readable_path_of(contents, static_cast<int>(entry))), m_newer_from)) {
                return true;
            }
        }
    }
    return false;
}

UnfinishedCopy LeftoverCopy::compared_with(const DriveContents& contents, const std::vector<int>& entries,
                                           const std::stop_token& stop) {
    m_hashes.clear();
    UnfinishedCopy found{.size = m_size, .compared = true};
    if (m_size == 0) {
        return found;
    }
    ClusterSearch search({.size = m_size, .made = m_made, .newer_from = m_newer_from, .cluster = m_cluster, .is_fat = m_is_fat}, stop);
    for (const int entry : entries) {
        const DriveEntry& listed = contents.entries.at(static_cast<std::size_t>(entry));
        if (!listed.folder && !listed.other_drive && listed.size > 0) {
            search.add_file(entry, m_root / readable_path_of(contents, entry), listed.size, found);
        }
    }
    try {
        each_head([&](Bytes head) { m_hashes.push_back(search.add_own_cluster(head)); });
    } catch (const std::system_error&) {
        found.stays = true;
        return found;
    }
    search.compare(found);
    // One that never held anything is nothing but zeros, as much of a song is.
    found.stays = search.holds_a_folder() || (search.holds_zeros() && has_newer_empty_folder(contents));
    std::ranges::sort(found.sharers);
    return found;
}

bool LeftoverCopy::is_written_over() {
    std::vector<std::uint64_t> now;
    try {
        each_head([&now](Bytes head) { now.push_back(hash_of(head)); });
    } catch (const std::system_error&) {
        // It cannot be told, so nothing may count on it.
        return true;
    }
    return std::exchange(m_hashes, now) != now;
}

void LeftoverCopy::remove() const {
    Removals().remove(m_path, false);
}

void compare_with_files(Leftovers& leftovers, LeftoverCopy& copy, const DriveContents& contents, const std::stop_token& stop) {
    // A file that a rescue folder holds is safe there.
    std::vector<int> others;
    for (std::size_t at = 0; at < contents.entries.size(); ++at) {
        const int entry = static_cast<int>(at);
        if (!contents.entries[at].folder && !leftovers.rescued.contains(entry)) {
            others.push_back(entry);
        }
    }
    leftovers.unfinished_copy = copy.compared_with(contents, others, stop);
}

} // namespace tidystick
