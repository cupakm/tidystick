// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "boot_files.h"

#include "error.h"
#include "set_order.h"

#include <QFile>
#include <QStringView>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <iterator>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include <sys/stat.h>

namespace tidystick {
namespace {

namespace fs = std::filesystem;

// Boot loaders, the kernels that the firmware or a boot sector reads itself, and the loaders' lists of what to start.
// The systems' own files need no line here, as they start by one of these. A star stands for any name or
// for the part of it before an ending. The places of Syslinux, GRUB, the Boot Loader Specification and extlinux are
// from their documentation, the others have no source.
constexpr auto boot_files = std::to_array<QStringView>({
    u"EFI/*.efi",
    u"EFI/*/*.efi",
    u"EFI/*/*/*.efi",
    u"loader/entries/*.conf",
    // Syslinux, whose loader can be put into any folder; on a stick made from a CD's files ISOLINUX.
    u"ldlinux.sys",
    u"*/ldlinux.sys",
    u"boot/*/ldlinux.sys",
    u"syslinux.cfg",
    u"syslinux/syslinux.cfg",
    u"boot/syslinux/syslinux.cfg",
    u"isolinux/isolinux.bin",
    u"boot/isolinux/isolinux.bin",
    // GRUB, its first version, and GRUB for DOS.
    u"boot/grub/grub.cfg",
    u"boot/grub2/grub.cfg",
    u"grub/grub.cfg",
    u"grub2/grub.cfg",
    u"boot/grub/menu.lst",
    u"boot/grub/grub.conf",
    u"grldr",
    // U-Boot, and the Raspberry Pi.
    u"extlinux/extlinux.conf",
    u"boot/extlinux/extlinux.conf",
    u"bootcode.bin",
    u"start4.elf",
    u"kernel8.img",
    u"kernel_2712.img",
    // Windows, old and new, and DOS.
    u"bootmgr",
    u"ntldr",
    u"io.sys",
    u"kernel.sys",
});

constexpr QChar separator = u'/';
static_assert(std::ranges::all_of(boot_files, [](QStringView pattern) {
    qsizetype names = 1;
    for (qsizetype place = 0; place < pattern.size(); ++place) {
        names += pattern[place] == separator ? 1 : 0;
    }
    return names <= deepest_boot_file;
}));

bool fits(QStringView pattern, QStringView name) {
    return pattern.startsWith(u'*') ? name.endsWith(pattern.sliced(1), Qt::CaseInsensitive)
                                    : name.compare(pattern, Qt::CaseInsensitive) == 0;
}

enum class Fit {
    none,
    folder, // such a file may be somewhere in it
    file,
};

using Parts = QList<QStringView>;

Fit fit(const Parts& parts, const QStringList& path) {
    const auto name_fits = [](const QString& name, QStringView part) { return fits(part, name); };
    if (path.size() > parts.size() ||
        !std::ranges::equal(path, std::span(parts).first(static_cast<std::size_t>(path.size())), name_fits)) {
        return Fit::none;
    }
    return path.size() == parts.size() ? Fit::file : Fit::folder;
}

bool some_fit(const QStringList& path, Fit wanted) {
    static const std::vector<Parts> patterns = [] {
        std::vector<Parts> split;
        std::ranges::transform(boot_files, std::back_inserter(split),
                               [](QStringView pattern) { return pattern.split(separator); });
        return split;
    }();
    return std::ranges::any_of(patterns, [&](const Parts& parts) { return fit(parts, path) == wanted; });
}

} // namespace

bool is_boot_file(const QStringList& path) {
    return some_fit(path, Fit::file);
}

std::optional<fs::path> find_boot_file(const fs::path& root) {
    const dev_t device = device_of(root);
    struct Folder {
        QStringList path;
        fs::path place;
    };
    std::vector<Folder> folders{{{}, root}};
    for (std::size_t next = 0; next < folders.size(); ++next) {
        const Folder folder = folders[next];
        // What an interrupted run left in its work folders counts as where it belongs.
        for (const auto& [name, place] : entries_brought_back(folder.place)) {
            const QStringList path = folder.path + QStringList{QFile::decodeName(name.c_str())};
            const bool file = some_fit(path, Fit::file);
            if (!file && !some_fit(path, Fit::folder)) {
                continue;
            }
            struct stat status{};
            if (lstat(place.c_str(), &status) != 0) {
                // The system never lets a folder be in itself: on a damaged drive the folder holds one above it.
                if (errno == ELOOP) {
                    throw Refusal({ErrorKind::damaged_folder, QFile::encodeName(folder.path.join(separator)).toStdString()});
                }
                // Under a damaged name nothing is found: the name alone counts then.
                if (errno != ENOENT) {
                    throw fs::filesystem_error("stat", place, std::error_code(errno, std::generic_category()));
                }
            }
            if (S_ISDIR(status.st_mode)) {
                // Another drive mounted on a folder is not part of this one.
                if (status.st_dev == device) {
                    folders.push_back({path, place});
                }
            } else if (file) {
                return QFile::encodeName(path.join(separator)).toStdString();
            }
        }
    }
    return std::nullopt;
}

} // namespace tidystick
