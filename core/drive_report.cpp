// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "drive_report.h"

#include "drive_names.h"
#include "name_order.h"

#include <QFile>

#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <map>
#include <ranges>

namespace tidystick {
namespace {

QString decoded(const std::string& name) {
    return QFile::decodeName(name.c_str());
}

std::size_t index_of(int entry) {
    return static_cast<std::size_t>(entry);
}

QString ending_of(const QString& name) {
    const qsizetype dot = name.lastIndexOf(u'.');
    // A name that only starts with a dot has no ending.
    return dot <= 0 ? QString() : name.sliced(dot + 1).toLower();
}

// How many of the folder's entries a run of the others in name order leaves out; they are the ones to move.
int out_of_place(const DriveContents& contents, const std::vector<int>& entries, const NameOrder& comes_first) {
    std::vector<QString> names;
    names.reserve(entries.size());
    for (const int entry : entries) {
        names.push_back(decoded(contents.entries[index_of(entry)].name));
    }
    auto by_name = std::views::iota(std::size_t{0}, names.size()) | std::ranges::to<std::vector>();
    std::ranges::sort(by_name, [&](std::size_t left, std::size_t right) { return comes_first(names[left], names[right]); });
    // Beside each entry, its rank in name order.
    std::vector<int> ranks(names.size());
    for (std::size_t rank = 0; rank < by_name.size(); ++rank) {
        ranks[by_name[rank]] = static_cast<int>(rank);
    }
    const std::vector<bool> stayed = longest_growing(ranks);
    return static_cast<int>(std::ranges::count(stayed, false));
}

} // namespace

ContentsReport report_on(const DriveContents& contents) {
    ContentsReport report{.unreadable_folders = contents.unreadable_folders};
    const std::size_t count = contents.entries.size();
    // Beside each entry: the trash folder it is, or is inside, else none.
    std::vector<int> trash_root(count, no_entry);
    std::map<QString, FileType> types;
    std::map<int, TrashFolder> trash;
    for (std::size_t at = 0; at < count; ++at) {
        const DriveEntry& entry = contents.entries[at];
        if (entry.parent == no_entry) {
            continue;
        }
        const bool is_trash = entry.parent == top_entry && entry.folder && is_trash_name(decoded(entry.name));
        trash_root[at] = is_trash ? static_cast<int>(at) : trash_root[index_of(entry.parent)];
        if (is_trash) {
            trash[static_cast<int>(at)].name = decoded(entry.name);
        } else if (trash_root[at] != no_entry) {
            TrashFolder& folder = trash[trash_root[at]];
            folder.files += entry.folder ? 0 : 1;
            folder.bytes += entry.size;
        } else if (entry.folder) {
            ++report.folders;
        } else {
            ++report.files;
            report.bytes += entry.size;
            FileType& type = types[ending_of(decoded(entry.name))];
            type.files += 1;
            type.bytes += entry.size;
        }
    }
    for (auto& [ending, type] : types) {
        type.ending = ending;
        report.types.push_back(type);
    }
    std::ranges::stable_sort(report.types, std::greater<>(), &FileType::bytes);
    for (auto& [entry, folder] : trash) {
        report.trash.push_back(folder);
    }

    const NameOrder comes_first;
    for (std::size_t at = 0; at < count; ++at) {
        const DriveEntry& folder = contents.entries[at];
        if (!folder.folder || trash_root[at] != no_entry) {
            continue;
        }
        std::vector<int> shown;
        std::ranges::copy_if(folder.children, std::back_inserter(shown),
                             [&](int child) { return trash_root[index_of(child)] == no_entry; });
        if (shown.size() < 2) {
            continue;
        }
        ++report.ordered_folders;
        const int out = out_of_place(contents, shown, comes_first);
        if (out == 0) {
            ++report.folders_in_order;
            continue;
        }
        const QString path = at == index_of(top_entry) ? QStringLiteral("/")
                                                        : u'/' + QFile::decodeName(path_of(contents, static_cast<int>(at)).c_str());
        report.unordered.push_back({.path = path, .entries = static_cast<int>(shown.size()), .out_of_place = out});
    }
    std::ranges::stable_sort(report.unordered, std::greater<>(), &UnorderedFolder::out_of_place);
    return report;
}

} // namespace tidystick
