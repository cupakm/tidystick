// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "arrangement.h"

#include "boot_files.h"
#include "name_order.h"
#include "set_order.h"

#include <QFile>

#include <algorithm>
#include <compare>
#include <cstdlib>
#include <iterator>
#include <map>
#include <ranges>
#include <set>
#include <string>
#include <tuple>
#include <utility>

namespace tidystick {
namespace {

std::size_t index_of(int number) {
    return static_cast<std::size_t>(number);
}

QString decoded(const std::string& name) {
    return QFile::decodeName(name.c_str());
}

} // namespace

Arrangement::Arrangement(DriveContents contents) : m_seen(std::move(contents)) {
    for (std::size_t number = 0; number < m_seen.entries.size(); ++number) {
        const DriveEntry& seen = m_seen.entries[number];
        m_plan.push_back({.name = seen.name,
                          .folder = seen.folder,
                          .on_drive = static_cast<int>(number),
                          .parent = seen.parent,
                          .children = seen.children});
        m_details.push_back({.size = seen.size,
                             .modified = seen.modified,
                             .audio = !seen.folder && is_audio_name(decoded(seen.name))});
    }
}

QString Arrangement::name(int number) const {
    return decoded(entry(number).name);
}

const std::optional<AudioTags>& Arrangement::tags(int number) const {
    static const std::optional<AudioTags> none;
    // A name that is no audio file's shows no title; the tags come back with a name that is.
    return details(number).audio ? details(number).tags : none;
}

void Arrangement::set_tags(int number, const std::optional<AudioTags>& tags) {
    details(number).tags = tags;
}

std::optional<AudioFormat> Arrangement::conversion(int number) const {
    const std::optional<Conversion>& converted = entry(number).conversion;
    return converted ? std::optional(converted->target) : std::nullopt;
}

QString Arrangement::original_ending(int number) const {
    const PlannedEntry& planned = entry(number);
    const QString original = planned.on_drive != no_entry ? decoded(seen_entry(planned.on_drive).name)
                                                          : decoded(planned.source.filename().string());
    const qsizetype dot = original.lastIndexOf(u'.');
    return dot > 0 ? original.sliced(dot) : QString();
}

AudioFormat Arrangement::source_format(int number) const {
    // Not tags(), which hides them for a name that is no audio file's.
    const std::optional<AudioTags>& read = details(number).tags;
    if (read && read->format != AudioFormat::unknown) {
        return read->format;
    }
    return format_of_ending(original_ending(number));
}

bool Arrangement::loses_more(int number) const {
    const std::optional<AudioFormat> target = conversion(number);
    return target && is_lossy(*target) && is_lossy(source_format(number));
}

std::filesystem::path Arrangement::readable_path(int number, const std::filesystem::path& root) const {
    const PlannedEntry& planned = entry(number);
    return planned.on_drive == no_entry ? planned.source : root / readable_path_of(m_seen, planned.on_drive);
}

bool Arrangement::is_trash(int number) const {
    const PlannedEntry& planned = entry(number);
    return planned.folder && planned.parent == top_entry && is_trash_name(name(number));
}

std::uintmax_t Arrangement::size_to_come(int number, const ConversionSettings& settings) const {
    const Details& about = details(number);
    const auto target = conversion(number);
    return target ? estimated_size(settings.conversion_to(*target), about.tags.value_or(AudioTags{}), about.size) : about.size;
}

std::uintmax_t Arrangement::bytes_under(int number, bool on_drive_now, const ConversionSettings& settings) const {
    std::uintmax_t bytes = 0;
    std::vector<int> waiting{number};
    while (!waiting.empty()) {
        const int next = waiting.back();
        waiting.pop_back();
        if (on_drive_now) {
            bytes += entry(next).on_drive != no_entry ? details(next).size : 0;
        } else if (!is_deleted(next)) {
            bytes += size_to_come(next, settings);
        }
        std::ranges::copy(children(next), std::back_inserter(waiting));
    }
    return bytes;
}

bool Arrangement::is_within(int inner, int outer) const {
    for (int at = inner; at != no_entry; at = entry(at).parent) {
        if (at == outer) {
            return true;
        }
    }
    return false;
}

bool Arrangement::has_ancestor_in(int number, const std::set<int>& entries) const {
    for (int at = entry(number).parent; at != no_entry; at = entry(at).parent) {
        if (entries.contains(at)) {
            return true;
        }
    }
    return false;
}

std::vector<int> Arrangement::all_entries() const {
    std::vector<int> all;
    if (!m_plan.empty()) {
        all.push_back(top_entry);
    }
    for (std::size_t next = 0; next < all.size(); ++next) {
        std::ranges::copy(children(all[next]), std::back_inserter(all));
    }
    return all;
}

std::vector<int> Arrangement::shown_entries() const {
    std::vector<int> shown;
    if (!m_plan.empty()) {
        shown.push_back(top_entry);
    }
    for (std::size_t next = 0; next < shown.size(); ++next) {
        if (!is_trash(shown[next])) {
            std::ranges::copy(children(shown[next]), std::back_inserter(shown));
        }
    }
    return shown;
}

bool Arrangement::has_audio() const {
    return std::ranges::any_of(shown_entries(), [this](int number) { return is_audio(number); });
}

bool Arrangement::was_top_folder(const QString& name) const {
    return std::ranges::any_of(m_seen.entries, [&name](const DriveEntry& seen) {
        return seen.folder && seen.parent == top_entry && name_key(decoded(seen.name)) == name_key(name);
    });
}

bool Arrangement::differs_from_drive() const {
    return std::ranges::any_of(all_entries(), [this](int number) {
        const PlannedEntry& planned = entry(number);
        if (planned.on_drive == no_entry || seen_entry(planned.on_drive).name != planned.name || planned.deleted ||
            planned.conversion) {
            return true;
        }
        std::vector<int> on_drive;
        std::ranges::transform(planned.children, std::back_inserter(on_drive),
                               [this](int child) { return entry(child).on_drive; });
        return on_drive != seen_entry(planned.on_drive).children;
    });
}

DrivePlan Arrangement::write_plan(const ConversionSettings& settings) const {
    DrivePlan plan = m_plan;
    for (PlannedEntry& planned : plan) {
        std::erase_if(planned.children, [this](int child) { return is_deleted(child); });
        if (planned.deleted) {
            planned.conversion.reset();
        }
    }
    for (const int number : all_entries()) {
        PlannedEntry& planned = plan.at(index_of(number));
        if (!planned.conversion) {
            continue;
        }
        planned.conversion->settings = settings.of(planned.conversion->target);
        if (planned.on_drive == no_entry) {
            continue;
        }
        // The converted song is new, in the original's place under the name it is to have; the original goes once it
        // is whole on the drive.
        const auto converted = static_cast<int>(plan.size());
        plan.push_back({.name = planned.name,
                        .parent = planned.parent,
                        .conversion = planned.conversion,
                        .replaces = number});
        PlannedEntry& original = plan.at(index_of(number));
        std::ranges::replace(plan.at(index_of(original.parent)).children, number, converted);
        original.name = seen_entry(original.on_drive).name;
        original.deleted = true;
        original.conversion.reset();
    }
    return plan;
}

std::map<AudioFormat, int> Arrangement::conversions() const {
    std::map<AudioFormat, int> counts;
    for (const int number : all_entries()) {
        if (const auto target = conversion(number); target && !is_deleted(number)) {
            ++counts[*target];
        }
    }
    return counts;
}

bool Arrangement::has_lossy_conversions() const {
    return std::ranges::any_of(all_entries(), [this](int number) { return !is_deleted(number) && loses_more(number); });
}

std::vector<int> Arrangement::replaced_by_conversions() const {
    std::vector<int> replaced;
    std::ranges::copy_if(all_entries(), std::back_inserter(replaced), [this](int number) {
        return conversion(number) && !is_deleted(number) && entry(number).on_drive != no_entry;
    });
    return replaced;
}

std::uintmax_t Arrangement::bytes_to_delete() const {
    std::uintmax_t bytes = 0;
    for (const int number : all_entries()) {
        if (entry(number).on_drive != no_entry && (is_deleted(number) || conversion(number))) {
            bytes += details(number).size;
        }
    }
    return bytes;
}

std::uintmax_t Arrangement::bytes_to_delete_first() const {
    // The names that new entries and converted copies come to, in the folders of the drive.
    std::set<std::pair<int, QString>> coming;
    for (const int number : all_entries()) {
        if ((entry(number).on_drive == no_entry || conversion(number)) && !is_deleted(number)) {
            coming.emplace(entry(number).parent, name_key(name(number)));
        }
    }
    std::uintmax_t bytes = 0;
    for (const int number : all_entries()) {
        if (is_deleted(number) && entry(number).on_drive != no_entry && !is_replaced(number, coming)) {
            bytes += details(number).size;
        }
    }
    return bytes;
}

// A folder of the drive that is deleted holds it, as a new folder that is deleted does not make it go with it.
bool Arrangement::is_below_deleted_of_drive(int number) const {
    for (int at = entry(number).parent; at != no_entry; at = entry(at).parent) {
        if (is_deleted(at) && entry(at).on_drive != no_entry) {
            return true;
        }
    }
    return false;
}

// The name the drive can hold for the incoming entry, before a clash with another one is solved.
QString Arrangement::name_to_come(const IncomingEntry& incoming, int parent) const {
    QString name = name_for_drive(incoming.name, place_in(parent, incoming.folder));
    // A folder at the top that is named so would be taken for the drive's trash.
    if (parent == top_entry && incoming.folder && is_trash_name(name)) {
        name += u'_';
    }
    return name;
}

// Goes only when a new entry of its name, or of its folder's, is in place: the write needs room for both until then.
// As the write sees it: by the name and folder the entry has on the drive, not those it is wished to get.
bool Arrangement::is_replaced(int number, const std::set<std::pair<int, QString>>& coming) const {
    for (int at = number; at != no_entry && entry(at).on_drive != no_entry && is_deleted(at);) {
        const DriveEntry& listed = seen_entry(entry(at).on_drive);
        // An entry of the drive has its index in seen() for its number (asserted in entry()), so the seen
        // index of its parent is that parent's plan number here too.
        if (listed.parent != no_entry && !is_deleted(listed.parent)) {
            return coming.contains({listed.parent, name_key(decoded(listed.name))});
        }
        at = listed.parent;
    }
    return false;
}

QString Arrangement::path_on_drive(int number) const {
    const int on_drive = entry(number).on_drive;
    return QString::fromStdString(path_of(m_seen, on_drive).generic_string()) +
           (seen_entry(on_drive).folder ? QStringLiteral("/") : QString());
}

std::vector<int> Arrangement::deletions() const {
    std::vector<int> roots;
    for (const int number : all_entries()) {
        if (is_deleted(number) && entry(number).on_drive != no_entry && !is_below_deleted_of_drive(number)) {
            roots.push_back(number);
        }
    }
    return roots;
}

bool Arrangement::has_deletions() const {
    return std::ranges::any_of(all_entries(), [this](int number) {
        return is_deleted(number) && entry(number).on_drive != no_entry;
    });
}

bool Arrangement::has_trash_to_empty() const {
    return !m_plan.empty() && !empty_trash().empty();
}

std::uintmax_t Arrangement::trash_bytes() const {
    std::uintmax_t bytes = 0;
    for (const int number : m_plan.empty() ? std::vector<int>() : children(top_entry)) {
        bytes += is_trash(number) ? bytes_in(number) : 0;
    }
    return bytes;
}

std::uintmax_t Arrangement::bytes_to_copy(const ConversionSettings& settings) const {
    std::uintmax_t bytes = 0;
    for (const int number : all_entries()) {
        if (!is_deleted(number) && (conversion(number) || entry(number).on_drive == no_entry)) {
            bytes += size_to_come(number, settings);
        }
    }
    return bytes;
}

std::map<QString, int> Arrangement::by_key(int folder) const {
    std::map<QString, int> entries;
    for (const int number : children(folder)) {
        // The name of an entry that goes is free for another.
        if (!is_deleted(number)) {
            entries.emplace(name_key(name(number)), number);
        }
    }
    return entries;
}

std::map<QString, int>& Arrangement::known_names(std::map<int, std::map<QString, int>>& known, int folder) const {
    const auto found = known.find(folder);
    return found != known.end() ? found->second : known.emplace(folder, by_key(folder)).first->second;
}

Place Arrangement::place_in(int folder, bool is_folder) const {
    QStringList path;
    for (int at = folder; at != top_entry; at = entry(at).parent) {
        path.prepend(name(at));
    }
    return {.path = path, .folder = is_folder};
}

bool Arrangement::makes_boot_file(int number, int folder, const QString& as_name) const {
    std::vector<std::pair<int, QStringList>> waiting{{number, place_in(folder, true).path}};
    while (!waiting.empty()) {
        const auto [next, path] = std::move(waiting.back());
        waiting.pop_back();
        const QStringList here = path + QStringList{next == number && !as_name.isEmpty() ? as_name : name(next)};
        if (!entry(next).folder && is_boot_file(here)) {
            return true;
        }
        for (const int child : children(next)) {
            waiting.emplace_back(child, here);
        }
    }
    return false;
}

Arrangement::Move Arrangement::move(const std::vector<int>& entries, int folder, int row) const {
    Move result;
    if (is_deleted(folder) || is_other_drive(folder) || is_trash(folder)) {
        return result;
    }
    std::map<QString, int> taken = by_key(folder);
    const std::set<int> chosen(entries.begin(), entries.end());
    std::set<int> moving;
    std::map<int, std::vector<int>> after;
    std::vector<int> arriving;
    for (const int number : entries) {
        if (number == top_entry || has_ancestor_in(number, chosen) || is_within(folder, number) || is_trash(number) ||
            is_deleted(number)) {
            continue;
        }
        const int parent = entry(number).parent;
        if (parent != folder && makes_boot_file(number, folder)) {
            result.boot_files.append(name(number));
            continue;
        }
        const bool passes_for_trash = folder == top_entry && entry(number).folder && is_trash_name(name(number));
        if (parent != folder && (fault_in(name(number), place_in(folder, entry(number).folder)) != NameFault::none ||
                                 passes_for_trash || !taken.emplace(name_key(name(number)), number).second)) {
            result.name_taken.append(name(number));
            continue;
        }
        arriving.push_back(number);
        moving.insert(number);
        after.try_emplace(parent, children(parent));
    }
    if (arriving.empty()) {
        return result;
    }
    std::vector<int>& target = after.try_emplace(folder, children(folder)).first->second;
    const std::size_t at = row < 0 ? target.size() : std::min(index_of(row), target.size());
    target.insert(target.begin() + static_cast<std::ptrdiff_t>(at), top_entry);
    for (auto& [parent, list] : after) {
        std::erase_if(list, [&moving](int number) { return moving.contains(number); });
    }
    const auto mark = std::ranges::find(target, top_entry);
    target.insert(target.erase(mark), arriving.begin(), arriving.end());
    for (const auto& [parent, list] : after) {
        if (list != children(parent)) {
            result.change.folders.push_back({parent, children(parent), list});
        }
    }
    return result;
}

void Arrangement::sort_children(std::vector<int>& list, SortKey key) const {
    const NameOrder comes_first;
    const auto by_name = [this, &comes_first](int left, int right) { return comes_first(name(left), name(right)); };
    const auto trash_last = [this](int number) { return !is_trash(number); };
    if (key == SortKey::track) {
        // Only a folder's audio files have tracks; without one among them there is nothing to go by.
        const auto has_track = [this](int number) { return tags(number) && tags(number)->track != 0; };
        if (std::ranges::none_of(list, has_track)) {
            return;
        }
        std::ranges::stable_sort(list, by_name);
        const auto place = [this, &has_track](int number) {
            const int group = has_track(number) ? 0 : is_audio(number) ? 1 : 2;
            return std::tuple(group, group == 0 ? tags(number)->disc : 0, group == 0 ? tags(number)->track : 0);
        };
        std::ranges::stable_sort(list, {}, place);
    } else {
        std::ranges::stable_sort(list, by_name);
        if (key == SortKey::date) {
            std::ranges::stable_sort(list, {}, [this](int number) { return modified(number); });
        }
    }
    std::ranges::stable_partition(list, trash_last);
}

Arrangement::Change Arrangement::sort(int folder, SortKey key) const {
    Change change;
    for (const int number : shown_entries()) {
        if (entry(number).folder && !is_trash(number) && !is_deleted(number) && is_within(number, folder)) {
            std::vector<int> sorted = children(number);
            sort_children(sorted, key);
            if (sorted != children(number)) {
                change.folders.push_back({number, children(number), std::move(sorted)});
            }
        }
    }
    return change;
}

Arrangement::Change Arrangement::take_out(const std::vector<int>& entries) const {
    const std::set<int> chosen(entries.begin(), entries.end());
    std::map<int, std::vector<int>> after;
    for (const int number : entries) {
        if (has_ancestor_in(number, chosen)) {
            continue;
        }
        std::vector<int> inside{number};
        for (std::size_t next = 0; next < inside.size(); ++next) {
            if (entry(inside[next]).on_drive != no_entry) {
                return {};
            }
            std::ranges::copy(children(inside[next]), std::back_inserter(inside));
        }
        const int parent = entry(number).parent;
        std::erase(after.try_emplace(parent, children(parent)).first->second, number);
    }
    Change change;
    for (auto& [parent, list] : after) {
        change.folders.push_back({parent, children(parent), std::move(list)});
    }
    return change;
}

bool Arrangement::holds_entry_of_drive(int number) const {
    std::vector<int> inside{number};
    for (std::size_t next = 0; next < inside.size(); ++next) {
        if (entry(inside[next]).on_drive != no_entry) {
            return true;
        }
        std::ranges::copy(children(inside[next]), std::back_inserter(inside));
    }
    return false;
}

bool Arrangement::holds_other_drive(int number) const {
    std::vector<int> inside{number};
    for (std::size_t next = 0; next < inside.size(); ++next) {
        const int on_drive = entry(inside[next]).on_drive;
        if (on_drive != no_entry && seen_entry(on_drive).other_drive) {
            return true;
        }
        std::ranges::copy(children(inside[next]), std::back_inserter(inside));
    }
    return false;
}

bool Arrangement::is_other_drive(int number) const {
    return number != top_entry && entry(number).on_drive != no_entry && seen_entry(entry(number).on_drive).other_drive;
}

Arrangement::Change Arrangement::delete_entries(const std::vector<int>& entries) const {
    // A folder that stays does not take along what is chosen in it.
    const auto stays = [this](int number) { return !is_trash(number) && holds_other_drive(number); };
    std::set<int> chosen;
    std::ranges::copy_if(entries, std::inserter(chosen, chosen.end()), [&stays](int number) { return !stays(number); });
    Change change;
    std::map<int, std::vector<int>> after;
    const auto mark_deleted = [this, &change](int number) {
        if (!is_deleted(number)) {
            EntryChange deletion = unchanged(number);
            deletion.deleted_after = true;
            change.entries.push_back(std::move(deletion));
        }
    };
    const auto mark_all = [this, &mark_deleted](int number) {
        std::vector<int> inside{number};
        for (std::size_t next = 0; next < inside.size(); ++next) {
            mark_deleted(inside[next]);
            std::ranges::copy(children(inside[next]), std::back_inserter(inside));
        }
    };
    for (const int number : entries) {
        if (number == top_entry || stays(number) || has_ancestor_in(number, chosen) || is_deleted(number)) {
            continue;
        }
        if (is_trash(number)) {
            // Emptied, not deleted: what holds another drive stays, the rest of what is in it goes.
            std::vector<int> inside(children(number).begin(), children(number).end());
            for (std::size_t next = 0; next < inside.size(); ++next) {
                if (holds_other_drive(inside[next])) {
                    std::ranges::copy(children(inside[next]), std::back_inserter(inside));
                } else {
                    mark_all(inside[next]);
                }
            }
        } else if (!holds_entry_of_drive(number) && !is_deleted(entry(number).parent)) {
            const int parent = entry(number).parent;
            std::erase(after.try_emplace(parent, children(parent)).first->second, number);
        } else {
            mark_all(number);
        }
    }
    for (auto& [parent, list] : after) {
        change.folders.push_back({parent, children(parent), std::move(list)});
    }
    return change;
}

Arrangement::Change Arrangement::empty_trash() const {
    std::vector<int> trashes;
    std::ranges::copy_if(children(top_entry), std::back_inserter(trashes), [this](int number) { return is_trash(number); });
    return delete_entries(trashes);
}

NameProblem Arrangement::own_name_problem(int number, const QString& name) const {
    const PlannedEntry& planned = entry(number);
    switch (fault_in(name, place_in(planned.parent, planned.folder))) {
    case NameFault::none:
        break;
    case NameFault::empty:
        return NameProblem::empty;
    case NameFault::character:
        return NameProblem::character;
    case NameFault::end:
        return NameProblem::end;
    case NameFault::too_long:
        return NameProblem::too_long;
    case NameFault::reserved:
        return NameProblem::reserved;
    }
    // Such a folder would be taken for a trash, and its files for deleted ones.
    if (planned.parent == top_entry && planned.folder && is_trash_name(name)) {
        return NameProblem::reserved;
    }
    return NameProblem::none;
}

NameProblem Arrangement::name_problem(int number, const QString& name) const {
    const PlannedEntry& planned = entry(number);
    if (const NameProblem problem = own_name_problem(number, name); problem != NameProblem::none) {
        return problem;
    }
    const QString key = name_key(name);
    const bool taken = std::ranges::any_of(children(planned.parent), [&](int other) {
        return other != number && !is_deleted(other) && name_key(this->name(other)) == key;
    });
    if (taken) {
        return NameProblem::taken;
    }
    // The name it would get, without copying the list for it.
    return makes_boot_file(number, planned.parent, name) ? NameProblem::boot_file : NameProblem::none;
}

Arrangement::Change Arrangement::rename(int number, const QString& name) const {
    const std::string encoded = QFile::encodeName(name).toStdString();
    if (number == top_entry || is_trash(number) || is_deleted(number) || encoded == entry(number).name ||
        name_problem(number, name) != NameProblem::none) {
        return {};
    }
    Change change;
    EntryChange renaming = unchanged(number);
    renaming.name_after = encoded;
    // A name typed is the user's own, whatever it was before.
    renaming.numbered_after = false;
    change.entries.push_back(std::move(renaming));
    return change;
}

Arrangement::EntryChange Arrangement::unchanged(int number) const {
    const PlannedEntry& planned = entry(number);
    const bool numbered = m_numbered.contains(number);
    return {.entry = number,
            .name_before = planned.name,
            .name_after = planned.name,
            .deleted_before = planned.deleted,
            .deleted_after = planned.deleted,
            .numbered_before = numbered,
            .numbered_after = numbered,
            .converted_before = conversion(number),
            .converted_after = conversion(number)};
}

// ---- Conversions ----

std::vector<int> Arrangement::files_in(const std::vector<int>& entries) const {
    std::vector<int> files;
    std::set<int> listed;
    for (const int chosen : entries) {
        std::vector<int> waiting{chosen};
        while (!waiting.empty()) {
            const int next = waiting.back();
            waiting.pop_back();
            if (next == no_entry || is_deleted(next) || is_trash(next) || is_other_drive(next)) {
                continue;
            }
            if (!entry(next).folder) {
                if (listed.insert(next).second) {
                    files.push_back(next);
                }
                continue;
            }
            std::ranges::copy(std::views::reverse(children(next)), std::back_inserter(waiting));
        }
    }
    return files;
}

bool Arrangement::has_songs(const std::vector<int>& entries) const {
    return std::ranges::any_of(files_in(entries), [this](int number) { return is_audio(number); });
}

Arrangement::Converted Arrangement::convert(const std::vector<int>& entries, AudioFormat target) const {
    Converted result;
    // The names of each folder as the change leaves them.
    std::map<int, std::map<QString, int>> names;
    for (const int file : files_in(entries)) {
        if (!is_audio(file)) {
            ++result.not_audio;
            continue;
        }
        const std::optional<AudioFormat> now = conversion(file);
        // Converted to its own format, a song is no longer converted.
        const bool back = source_format(file) == target;
        if ((back && !now) || now == target) {
            ++result.same_format;
            continue;
        }
        const QString current = name(file);
        const qsizetype dot = current.lastIndexOf(u'.');
        const QString wanted = (dot > 0 ? current.first(dot) : current) + (back ? original_ending(file) : conversion_ending(target));
        const int parent = entry(file).parent;
        std::map<QString, int>& here = known_names(names, parent);
        const auto other = here.find(name_key(wanted));
        if ((other != here.end() && other->second != file) || own_name_problem(file, wanted) != NameProblem::none ||
            makes_boot_file(file, parent, wanted)) {
            result.refused.append(current);
            continue;
        }
        if (const auto own = here.find(name_key(current)); own != here.end() && own->second == file) {
            here.erase(own);
        }
        here.emplace(name_key(wanted), file);
        EntryChange change = unchanged(file);
        change.name_after = QFile::encodeName(wanted).toStdString();
        change.converted_after = back ? std::nullopt : std::optional(target);
        result.change.entries.push_back(std::move(change));
    }
    return result;
}

// ---- Numbers before the names ----

namespace {

constexpr int first_number = 1;
// Two digits, so that the names stay in order up to 99 entries; more entries need more.
constexpr int least_digits = 2;
constexpr int decimal_base = 10;
constexpr int most_digits = 9;
constexpr QChar number_separator = u' ';
constexpr qsizetype number_separator_size = 1;
// A name is more than its number.
constexpr qsizetype least_rest_size = 1;
// A run read from a folder may have lost entries: its neighbouring numbers are at most this far apart.
constexpr int max_run_gap = 5;

int digits_of(int count) {
    int digits = 1;
    for (int rest = count; rest >= decimal_base; rest /= decimal_base) {
        ++digits;
    }
    return digits;
}

int digits_for(int count) {
    return std::max(least_digits, digits_of(count));
}

// The digits at the start of a name, when a space and something more follow them.
struct NumberPrefix {
    int value = 0;
    int digits = 0;

    // What the prefix takes of the name: the digits and the space.
    [[nodiscard]] qsizetype size() const { return digits + number_separator_size; }
};

std::optional<NumberPrefix> number_prefix(const QString& name) {
    qsizetype digits = 0;
    while (digits < name.size() && name[digits] >= u'0' && name[digits] <= u'9') {
        ++digits;
    }
    if (digits < least_digits || digits > most_digits || name.size() < digits + number_separator_size + least_rest_size ||
        name[digits] != number_separator) {
        return std::nullopt;
    }
    return NumberPrefix{name.first(digits).toInt(), static_cast<int>(digits)};
}

std::string number_text(int number, int digits) {
    return QString::number(number).rightJustified(digits, u'0').toStdString() + number_separator.toLatin1();
}

} // namespace

std::set<int> Arrangement::own_numbers(const std::vector<int>& listed) const {
    std::set<int> own;
    std::map<int, std::vector<std::pair<int, int>>> by_digits;
    for (const int child : listed) {
        if (const auto prefix = number_prefix(name(child)); prefix && prefix->value >= first_number) {
            by_digits[prefix->digits].emplace_back(child, prefix->value);
            if (m_numbered.contains(child)) {
                own.insert(child);
            }
        }
    }
    // A run read from the drive: of the numbers of one width the largest group whose neighbours are a few apart (files
    // may have been deleted since), a number once only (the first of two is taken), and most of the names in it. A
    // number far from the group is a song's own. One name alone counts when it is the first.
    for (auto& [digits, found] : by_digits) {
        std::ranges::stable_sort(found, {}, &std::pair<int, int>::second);
        std::vector<std::vector<std::pair<int, int>>> groups;
        for (const auto& one : found) {
            if (groups.empty() || one.second - groups.back().back().second > max_run_gap) {
                groups.emplace_back();
            }
            if (groups.back().empty() || groups.back().back().second != one.second) {
                groups.back().push_back(one);
            }
        }
        const auto largest = std::ranges::max_element(groups, {}, [](const auto& group) { return group.size(); });
        if (largest == groups.end()) {
            continue;
        }
        // Ours only when its width is one number() writes for a count near the folder's and its values stay within a
        // slack of the count: a year ("1987 First") or a date ("20240101 News") in a name is its own, not a number of
        // ours. A run may have lost entries since, at most a gap per entry the folder holds.
        const int count = static_cast<int>(listed.size());
        const int beyond = count * max_run_gap;
        if (digits > digits_for(count + beyond) || largest->back().second > count + beyond) {
            continue;
        }
        const bool alone = listed.size() == 1 && largest->front().second == first_number && digits == least_digits;
        if (largest->size() * 2 > listed.size() && (largest->size() > 1 || alone)) {
            for (const auto& one : *largest) {
                own.insert(one.first);
            }
        }
    }
    return own;
}

std::vector<Arrangement::NumberWish> Arrangement::number_wishes(int folder, Numbering how) const {
    std::vector<NumberWish> wishes;
    for (const int number : shown_entries()) {
        if (!entry(number).folder || is_trash(number) || is_deleted(number) || !is_within(number, folder)) {
            continue;
        }
        std::vector<int> listed;
        std::ranges::copy_if(children(number), std::back_inserter(listed),
                             [this](int child) { return !is_deleted(child) && !is_trash(child); });
        const int digits = digits_for(static_cast<int>(listed.size()));
        const std::set<int> own = own_numbers(listed);
        int place = first_number;
        for (const int child : listed) {
            // Cut and put on the bytes of the name, which the user's computer may have written in a code of its own.
            std::string wanted = entry(child).name;
            if (const auto prefix = number_prefix(name(child)); prefix && own.contains(child)) {
                wanted.erase(0, static_cast<std::size_t>(prefix->size()));
            }
            if (how == Numbering::add) {
                wanted.insert(0, number_text(place, digits));
            }
            ++place;
            if (wanted != entry(child).name) {
                wishes.push_back({child, entry(child).name, wanted});
            }
        }
    }
    return wishes;
}

Arrangement::Numbered Arrangement::number(int folder, Numbering how) const {
    const std::vector<NumberWish> wishes = number_wishes(folder, how);
    // The entries that stand in a folder where a name changes.
    std::set<int> folders_changed;
    for (const NumberWish& wish : wishes) {
        folders_changed.insert(entry(wish.entry).parent);
    }
    std::vector<int> all_children;
    for (const int folder_changed : folders_changed) {
        std::ranges::copy(children(folder_changed), std::back_inserter(all_children));
    }
    // The names that cannot be given stay as they are, which can free or take a name for another: until none changes.
    Arrangement given = *this;
    std::set<int> refused;
    Numbered result;
    for (bool again = true; again;) {
        again = false;
        std::set<int> changing;
        for (const NumberWish& wish : wishes) {
            const bool refuse = refused.contains(wish.entry);
            given.changeable(wish.entry).name = refuse ? wish.before : wish.after;
            if (!refuse) {
                changing.insert(wish.entry);
            }
        }
        std::set<std::pair<int, QString>> claimed;
        for (const int child : all_children) {
            if (!changing.contains(child) && !is_deleted(child)) {
                claimed.emplace(entry(child).parent, name_key(given.name(child)));
            }
        }
        for (const NumberWish& wish : wishes) {
            if (refused.contains(wish.entry)) {
                continue;
            }
            const int parent = entry(wish.entry).parent;
            NameProblem problem = given.own_name_problem(wish.entry, given.name(wish.entry));
            if (problem == NameProblem::none && !claimed.emplace(parent, name_key(given.name(wish.entry))).second) {
                problem = NameProblem::taken;
            }
            if (problem == NameProblem::none && given.makes_boot_file(wish.entry, parent)) {
                problem = NameProblem::boot_file;
            }
            if (problem != NameProblem::none) {
                refused.insert(wish.entry);
                result.refused.emplace_back(name(wish.entry), problem);
                again = true;
                // The names under a folder read as its new name says until it is given back.
                if (problem == NameProblem::boot_file) {
                    break;
                }
            }
        }
    }
    for (const NumberWish& wish : wishes) {
        if (!refused.contains(wish.entry)) {
            EntryChange change = unchanged(wish.entry);
            change.name_before = wish.before;
            change.name_after = wish.after;
            change.numbered_after = how == Numbering::add;
            result.change.entries.push_back(std::move(change));
        }
    }
    return result;
}

int Arrangement::count_duplicates(const Incoming& incoming, int folder) const {
    // Where each incoming folder would go: an entry here, or no_entry when it is new.
    std::vector<int> targets(incoming.entries.size(), no_entry);
    std::map<int, std::map<QString, int>> known;
    int count = 0;
    for (std::size_t at = 0; at < targets.size(); ++at) {
        const IncomingEntry& arriving = incoming.entries[at];
        const int parent = arriving.parent < 0 ? folder : targets[index_of(arriving.parent)];
        if (parent == no_entry) {
            continue;
        }
        const auto& names = known_names(known, parent);
        const auto same = names.find(name_key(name_to_come(arriving, parent)));
        // A folder another drive is mounted on is no merge target and no duplicate: the dropped entry comes under a
        // free name, so it is not asked about.
        const bool on_mounted = same != names.end() && is_other_drive(same->second);
        const bool merged = same != names.end() && entry(same->second).folder && arriving.folder && !on_mounted;
        targets[at] = merged ? same->second : no_entry;
        // A folder over a file of its name, and a file over a folder, is no duplicate: it comes under a free name.
        count += same != names.end() && !merged && !on_mounted && entry(same->second).folder == arriving.folder ? 1 : 0;
    }
    return count;
}

int Arrangement::add_entry(const IncomingEntry& incoming, const QString& name, int parent) {
    m_plan.push_back({.name = QFile::encodeName(name).toStdString(),
                      .folder = incoming.folder,
                      .source = incoming.folder ? std::filesystem::path() : incoming.path,
                      .parent = parent});
    m_details.push_back({.size = incoming.size,
                         .modified = incoming.modified,
                         .audio = !incoming.folder && is_audio_name(name),
                         .name_before = name == incoming.name ? QString() : incoming.name});
    return static_cast<int>(m_plan.size()) - 1;
}

Arrangement::Change Arrangement::add(const Incoming& incoming, int folder, int row, DuplicatePolicy policy) {
    constexpr int left_out = no_entry;
    if (is_deleted(folder) || is_other_drive(folder) || is_trash(folder)) {
        return {};
    }
    std::vector<int> targets(incoming.entries.size(), left_out);
    // New children of entries that hang on the list already, and the names in each folder something comes to.
    std::map<int, std::vector<int>> arriving;
    std::map<int, std::map<QString, int>> known;
    const auto first_new = static_cast<int>(m_plan.size());
    for (std::size_t at = 0; at < targets.size(); ++at) {
        const IncomingEntry& next = incoming.entries[at];
        const int parent = next.parent < 0 ? folder : targets[index_of(next.parent)];
        if (parent == left_out) {
            continue;
        }
        QString name = name_to_come(next, parent);
        std::map<QString, int>& names = known_names(known, parent);
        if (const auto same = names.find(name_key(name)); same != names.end()) {
            // A folder another drive is mounted on is no merge target: the write refuses anything that comes into it,
            // so the dropped folder comes under a free name under either policy.
            const bool on_mounted = is_other_drive(same->second);
            if (next.folder && entry(same->second).folder && !on_mounted) {
                targets[at] = same->second;
                continue;
            }
            // A folder over a file of its name, and a file over a folder, is no duplicate of it: it comes under a
            // free name under either policy, and "Leave those out" does not drop it whole.
            const bool differs_in_kind = entry(same->second).folder != next.folder;
            if (!differs_in_kind && !on_mounted && policy == DuplicatePolicy::leave_out && same->second < first_new) {
                // Two dropped files of one name are both wanted; only what is on the list already is left out.
                continue;
            }
            name = free_name(name, next.folder,
                             [&names](const QString& candidate) { return names.contains(name_key(candidate)); });
        }
        targets[at] = add_entry(next, name, parent);
        names.emplace(name_key(name), targets[at]);
        if (parent >= first_new) {
            changeable(parent).children.push_back(targets[at]);
        } else {
            arriving[parent].push_back(targets[at]);
        }
    }
    Change change;
    for (const auto& [parent, list] : arriving) {
        if (list.empty()) {
            continue;
        }
        std::vector<int> after = children(parent);
        const std::size_t at = parent != folder || row < 0 ? after.size() : std::min(index_of(row), after.size());
        after.insert(after.begin() + static_cast<std::ptrdiff_t>(at), list.begin(), list.end());
        change.folders.push_back({parent, children(parent), std::move(after)});
    }
    return change;
}

void Arrangement::set_children(int folder, std::vector<int> list) {
    for (const int number : list) {
        changeable(number).parent = folder;
    }
    changeable(folder).children = std::move(list);
}

void Arrangement::set_entry(int number, const std::string& name, bool deleted, bool numbered,
                            std::optional<AudioFormat> converted) {
    PlannedEntry& planned = changeable(number);
    planned.name = name;
    planned.deleted = deleted;
    planned.conversion = converted ? std::optional(Conversion{*converted, default_settings(*converted)}) : std::nullopt;
    if (numbered) {
        m_numbered.insert(number);
    } else {
        m_numbered.erase(number);
    }
    details(number).audio = !planned.folder && is_audio_name(decoded(name));
}

void Arrangement::apply(const Change& change) {
    for (const FolderChange& one : change.folders) {
        set_children(one.folder, one.after);
    }
    for (const EntryChange& one : change.entries) {
        set_entry(one.entry, one.name_after, one.deleted_after, one.numbered_after, one.converted_after);
    }
    update_marks();
}

void Arrangement::take_back(const Change& change) {
    for (const FolderChange& one : change.folders) {
        set_children(one.folder, one.before);
    }
    for (const EntryChange& one : change.entries) {
        set_entry(one.entry, one.name_before, one.deleted_before, one.numbered_before, one.converted_before);
    }
    update_marks();
}

void Arrangement::mark_children(int folder) {
    const std::vector<int>& list = children(folder);
    const int folder_on_drive = entry(folder).on_drive;
    // The places the entries that stayed in this folder have on the drive; -1 for the others.
    std::map<int, int> place_on_drive;
    if (folder_on_drive != no_entry) {
        for (const int child : seen_entry(folder_on_drive).children) {
            place_on_drive.emplace(child, static_cast<int>(place_on_drive.size()));
        }
    }
    // What is to go leaves no gap behind that others would have been moved over.
    std::vector<int> staying;
    std::ranges::copy_if(list, std::back_inserter(staying), [this](int number) { return !is_deleted(number); });
    std::vector<int> places;
    for (const int number : staying) {
        const auto found = place_on_drive.find(entry(number).on_drive);
        places.push_back(found == place_on_drive.end() ? -1 : found->second);
    }
    const std::vector<bool> stayed = longest_growing(places);
    std::size_t next_staying = 0;
    for (const int number : list) {
        if (is_deleted(number)) {
            details(number).mark = Mark::deleted;
            continue;
        }
        const bool stays = stayed[next_staying++];
        const PlannedEntry& planned = entry(number);
        const bool renamed = planned.on_drive != no_entry && planned.name != seen_entry(planned.on_drive).name;
        if (planned.on_drive == no_entry) {
            details(number).mark = Mark::added;
        } else if (planned.conversion) {
            details(number).mark = Mark::converted;
        } else if (stays) {
            details(number).mark = renamed ? Mark::renamed : Mark::none;
        } else {
            details(number).mark = renamed ? Mark::moved_renamed : Mark::moved;
        }
    }
}

void Arrangement::update_marks() {
    const std::vector<int> all = all_entries();
    for (const int number : all) {
        mark_children(number);
    }
    for (const int number : std::views::reverse(all)) {
        const int parent = entry(number).parent;
        if (number != top_entry && mark(number) != Mark::none && mark(parent) == Mark::none) {
            details(parent).mark = Mark::inside;
        }
    }
    if (!m_plan.empty()) {
        details(top_entry).mark = Mark::none;
    }
}

// Finds each wanted entry's counterpart on the drive as it is now, the surest first.
class Arrangement::Rebase {
public:
    Rebase(const Arrangement& old, const DriveContents& fresh) : m_old(old), m_result(fresh) {
        for (std::size_t number = 0; number < fresh.entries.size(); ++number) {
            m_fresh_by_path.emplace(path_of(fresh, static_cast<int>(number)), static_cast<int>(number));
        }
        for (std::size_t number = 0; number < old.m_seen.entries.size(); ++number) {
            m_old_by_path.emplace(path_of(old.m_seen, static_cast<int>(number)), static_cast<int>(number));
        }
        list_waiting();
        m_old_files = files_by_size(old.m_seen);
        m_fresh_files = files_by_size(fresh);
        m_counterparts.assign(old.m_plan.size(), no_entry);
        use(top_entry, top_entry);
        const std::vector<int> all = old.all_entries();
        list_places(all);
        // What stays comes first, so that no deleted folder is taken for the one that has its place by now.
        match_staying_folders(all);
        for (const int number : all) {
            if (old.entry(number).folder) {
                follow_moves(number);
            }
        }
        for (const int number : all) {
            if (old.is_deleted(number)) {
                match_folder(number);
            }
        }
        // A song converted into a new folder has its copy there.
        for (const int number : all) {
            if (old.entry(number).folder && old.entry(number).on_drive == no_entry) {
                match_at_target(number, true);
            }
        }
        for (const int number : all) {
            match_converted(number);
        }
        for (const bool exact : {true, false}) {
            for (const int number : all) {
                match_at_old_place(number, exact);
            }
            // Folders come before what is in them, so the wanted place of an entry is known when its turn comes.
            for (const int number : all) {
                match_at_target(number, exact);
            }
            if (exact) {
                for (const int number : all) {
                    match_left_out(number);
                }
                for (const int number : all) {
                    if (!old.entry(number).folder) {
                        follow_moves(number);
                    }
                }
                keep_last_copies(all);
            }
        }
        keep_originals_in_doubt(all);
        for (const int number : all) {
            keep_new(number);
        }
        list_parents(all);
        carry_deletions(all);
        carry_replaced();
        sort_out_conversions(all);
        list_given_names(all);
        settle_names();
        carry_names_and_conversions();
        name_new(all);
    }

    std::optional<Arrangement> take() {
        // What goes hangs where the list had it, or, where folders that go would stand in each other so, where it is.
        for (const bool deleted_in_place : {false, true}) {
            hang_entries(deleted_in_place);
            const bool all_kept = std::ranges::count_if(m_result.all_entries(), [this](int number) {
                return m_result.entry(number).on_drive != no_entry;
            }) == std::ssize(m_result.m_seen.entries);
            if (all_kept) {
                m_result.update_marks();
                return std::move(m_result);
            }
        }
        // Folders that would stand in each other, as their own places are gone, hang on no folder of the drive: the
        // wishes cannot be carried over.
        return std::nullopt;
    }

    // The new entries that were dropped, by their names in the list; what is in a dropped folder is not named.
    [[nodiscard]] const QStringList& dropped() const { return m_dropped; }

private:
    // Sets the children of every folder of the result: in the order of the list, then what is new on the drive.
    void hang_entries(bool deleted_in_place) {
        std::map<int, std::vector<int>> wanted;
        std::set<int> placed;
        const auto is_put_back = [&](int fresh) {
            return m_sent_back.contains(fresh) || (deleted_in_place && m_result.entry(fresh).on_drive != no_entry &&
                                                   m_result.is_deleted(fresh));
        };
        for (const int number : m_old.all_entries()) {
            const int counterpart = m_counterparts[index_of(number)];
            const int parent = wanted_parent(number);
            if (number != top_entry && counterpart != no_entry && parent != no_entry && !is_put_back(counterpart)) {
                wanted[parent].push_back(counterpart);
                placed.insert(counterpart);
            }
        }
        std::vector<int> put_back_later;
        for (const DriveEntry& seen : m_result.m_seen.entries) {
            for (const int child : seen.children) {
                if (is_put_back(child)) {
                    put_back_later.push_back(child);
                } else if (!placed.contains(child)) {
                    wanted[m_result.seen_entry(child).parent].push_back(child);
                }
            }
        }
        for (const int child : put_back_later) {
            put_back(child, wanted[m_result.seen_entry(child).parent]);
        }
        for (std::size_t folder = 0; folder < m_result.m_plan.size(); ++folder) {
            m_result.set_children(static_cast<int>(folder), wanted[static_cast<int>(folder)]);
        }
    }

    void use(int number, int counterpart) {
        m_used.insert(counterpart);
        m_holders[counterpart] = number;
        m_counterparts[index_of(number)] = counterpart;
        // Of another file, or of a song in another format, they are read anew.
        m_result.details(counterpart).tags =
            is_same_file(number, counterpart, false) && !is_converted_copy(number, counterpart) ? m_old.details(number).tags
                                                                                                : std::nullopt;
    }

    // Whether the fresh entry, matched with a song that is converted on its way, is no longer the source: only the
    // original is under the name that was seen.
    [[nodiscard]] bool is_converted_copy(int number, int fresh) const {
        const PlannedEntry& planned = m_old.entry(number);
        return planned.conversion &&
               (planned.on_drive == no_entry || m_result.seen_entry(fresh).name != m_old.seen_entry(planned.on_drive).name);
    }

    // Into its own folder's list, behind the nearest of those that stand before it on the drive.
    void put_back(int fresh, std::vector<int>& list) const {
        const std::vector<int>& seen = m_result.seen_entry(m_result.seen_entry(fresh).parent).children;
        auto place = list.begin();
        for (auto before = std::ranges::find(seen, fresh); before != seen.begin();) {
            --before;
            if (const auto found = std::ranges::find(list, *before); found != list.end()) {
                place = std::next(found);
                break;
            }
        }
        list.insert(place, fresh);
    }

    [[nodiscard]] int wanted_parent(int number) const {
        const int parent = m_old.entry(number).parent;
        return parent == no_entry ? no_entry : m_counterparts[index_of(parent)];
    }

    // FAT counts time in steps of two seconds.
    static bool is_within_a_step(std::int64_t one, std::int64_t other) {
        constexpr std::int64_t time_step = 2;
        return std::abs(one - other) <= time_step;
    }

    // It does so from 1980 on (a day later, for any time zone), so an older time of the computer is another one there.
    static constexpr std::int64_t first_time = 315'619'200;
    static bool is_same_time(std::int64_t wanted, std::int64_t on_drive) {
        return is_within_a_step(wanted, on_drive) || wanted < first_time;
    }

    // An exact match has the size and the time too; a new song that is converted on its way only the time, which its
    // copy keeps.
    [[nodiscard]] bool is_match(int number, int fresh, bool exact) const {
        const bool file = !m_old.entry(number).folder;
        const bool converted_copy = m_old.entry(number).conversion && m_old.entry(number).on_drive == no_entry;
        return !m_used.contains(fresh) && m_result.entry(fresh).folder != file &&
               (!exact || !file || is_same_file(number, fresh, converted_copy));
    }

    [[nodiscard]] bool is_same_file(int number, int fresh, bool any_size) const {
        const Details& old = m_old.details(number);
        const Details& now = m_result.details(fresh);
        return (any_size || old.size == now.size) &&
               (m_old.entry(number).on_drive == no_entry ? is_same_time(old.modified, now.modified)
                                                         : is_time_of_drive(old.modified, now.modified, any_size));
    }

    // An entry of the drive keeps the time it was seen with; the copy of one without a date has none either, though it may
    // read as another one.
    static bool is_time_of_drive(std::int64_t seen, std::int64_t now, bool of_a_copy) {
        return is_within_a_step(seen, now) || (of_a_copy && seen < first_time && now < first_time);
    }

    // Where the entry was seen, in the folder it was in, wherever that is now; no_entry when nothing is there.
    [[nodiscard]] int seen_place(int number) const {
        const DriveEntry& seen = m_old.seen_entry(m_old.entry(number).on_drive);
        const int folder = m_counterparts[index_of(seen.parent)];
        const auto found = m_fresh_by_path.find(folder == no_entry ? path_of(m_old.m_seen, m_old.entry(number).on_drive)
                                                                   : path_of(m_result.m_seen, folder) / seen.name);
        return found == m_fresh_by_path.end() ? no_entry : found->second;
    }

    // Where the entry is wanted, in its folder as that is called now.
    [[nodiscard]] int wanted_place(int number) {
        const int folder = wanted_parent(number);
        if (folder == no_entry) {
            const auto found = m_fresh_by_path.find(m_wanted_paths[index_of(number)]);
            return found == m_fresh_by_path.end() ? no_entry : found->second;
        }
        return named(folder, name_key(m_old.name(number)));
    }

    // The fresh folder's entry of the name. One that waited there in a work folder for an old one of its name to go is
    // listed under a free name beside that one: it is known by the name it waits under, and comes before the old one.
    [[nodiscard]] int named(int folder, const QString& key) {
        const auto waiting = m_waiting.find({folder, key});
        if (waiting != m_waiting.end()) {
            return waiting->second;
        }
        const auto& names = names_on_drive(folder);
        const auto found = names.find(key);
        return found == names.end() || m_listed_by_free_name.contains(found->second) ? no_entry : found->second;
    }

    void list_waiting() {
        for (std::size_t number = 1; number < m_result.m_seen.entries.size(); ++number) {
            const int fresh = static_cast<int>(number);
            if (has_waited(fresh) && !waited_before(fresh)) {
                m_waiting.emplace(std::pair(m_result.seen_entry(fresh).parent, name_key(decoded(name_on_drive(m_result.seen_entry(fresh))))),
                                  fresh);
                // Nothing of the list was seen there or is wanted there: the name it is listed under is not its own.
                const bool one_lay_there = lay_there(fresh);
                if (!one_lay_there) {
                    m_fresh_by_path.erase(path_of(m_result.m_seen, fresh));
                }
                if (!one_lay_there || !m_result.entry(fresh).folder) {
                    m_listed_by_free_name.insert(fresh);
                }
            }
        }
    }

    // The name the entry really has there, wherever an interrupted write left it; it may be listed under a free one.
    [[nodiscard]] static std::string name_on_drive(const DriveEntry& entry) {
        return entry.left_at.empty() ? entry.name : std::filesystem::path(entry.left_at).filename().string();
    }

    // In a work folder, for the entry of its name to go.
    [[nodiscard]] bool has_waited(int fresh) const {
        const DriveEntry& entry = m_result.seen_entry(fresh);
        const std::string folder = std::filesystem::path(entry.left_at).parent_path().string();
        return (folder == first_work_folder || folder == second_work_folder) && name_on_drive(entry) != entry.name;
    }

    // It lay there when the list was made, so it is an entry of the list, wanted where that has it and not under the name
    // it waits under. A write brings back what waits before it moves anything, so one that lies there still has its path.
    [[nodiscard]] bool waited_before(int fresh) const {
        const auto found = m_old_by_path.find(path_of(m_result.m_seen, fresh));
        if (found == m_old_by_path.end()) {
            return false;
        }
        const DriveEntry& before = m_old.seen_entry(found->second);
        const DriveEntry& now = m_result.seen_entry(fresh);
        // Another one may wait where it did, once it was brought back and went on.
        return before.left_at == now.left_at && is_as_seen(before, now) &&
               std::ranges::equal(before.children, now.children, [this](int seen, int found_now) {
                   const DriveEntry& one = m_old.seen_entry(seen);
                   const DriveEntry& other = m_result.seen_entry(found_now);
                   return one.name == other.name && is_as_seen(one, other);
               });
    }

    // One lay there in the same place when the list was made: a folder may be that one still, changed by another program.
    [[nodiscard]] bool lay_there(int fresh) const {
        const auto found = m_old_by_path.find(path_of(m_result.m_seen, fresh));
        return found != m_old_by_path.end() && m_old.seen_entry(found->second).left_at == m_result.seen_entry(fresh).left_at &&
               m_old.seen_entry(found->second).folder == m_result.entry(fresh).folder;
    }

    // A file by its size and time; a folder's time tells nothing.
    static bool is_as_seen(const DriveEntry& before, const DriveEntry& now) {
        return before.folder == now.folder &&
               (now.folder || (before.size == now.size && is_within_a_step(before.modified, now.modified)));
    }

    // An entry that is no longer where it was seen was moved already, so what stands at its wanted place is it, even
    // where an equal one was seen there: that one is deleted, or was moved on in its turn, to its own wanted place. An
    // equal new file is only given what no deletion waits for: whether it was copied yet cannot be told, and its source
    // is still there.
    void follow_moves(int number) {
        const bool is_new = m_old.entry(number).on_drive == no_entry;
        if (number == top_entry || m_counterparts[index_of(number)] != no_entry || m_old.is_deleted(number) ||
            (is_new && m_old.entry(number).folder)) {
            return;
        }
        // A folder there may be it still, and so may a song to convert that another program changed: at its wanted place
        // only its time tells. Any other file there is not it, or it would have been matched.
        const bool folder = m_old.entry(number).folder;
        const int before = is_new ? no_entry : seen_place(number);
        if ((folder || m_old.entry(number).conversion) && before != no_entry && !m_used.contains(before)) {
            return;
        }
        std::vector<std::pair<int, int>> moves;
        for (int mover = number;;) {
            const int place = wanted_place(mover);
            const bool been_there = std::ranges::contains(moves, place, &std::pair<int, int>::second);
            if (place == no_entry || been_there || m_result.entry(place).folder != folder ||
                !(folder ? may_have_moved_to(mover, place)
                         : is_same_file(mover, place, m_old.entry(mover).conversion.has_value()))) {
                return;
            }
            moves.emplace_back(mover, place);
            const auto holder = m_holders.find(place);
            // In use without a holder: the original of a converted copy, which goes.
            const bool goes = holder == m_holders.end() ? m_used.contains(place) : m_old.is_deleted(holder->second);
            if (goes && is_new) {
                return;
            }
            if (holder == m_holders.end() || goes) {
                break;
            }
            mover = holder->second;
        }
        release(moves.back().second);
        for (const auto& [mover, place] : moves) {
            use(mover, place);
        }
    }

    // What is on the drive there is not deleted for an entry that was marked.
    void release(int fresh) {
        if (const auto holder = m_holders.find(fresh); holder != m_holders.end()) {
            m_counterparts[index_of(holder->second)] = no_entry;
            m_holders.erase(holder);
        }
        m_result.changeable(fresh).deleted = false;
    }

    // Whether what the folder at its wanted place holds speaks for it, against the one it is matched with now and a
    // deleted one that may be there still.
    [[nodiscard]] bool may_have_moved_to(int number, int place) const {
        const int now = m_counterparts[index_of(number)];
        return !is_deleted_one(number, place) &&
               (now == no_entry || likeness(number, place, Basis::either) >= likeness(number, now, Basis::either));
    }

    // Whatever became of the places: a file that stays and is found nowhere gets an equal one that would be deleted, so
    // that no write deletes the last copy of a file that is to stay. A file changed by another program counts as found
    // nowhere: nothing tells it from one that was put at its old place after it was moved.
    void keep_last_copies(const std::vector<int>& all) {
        std::multimap<std::uintmax_t, int> going;
        for (const int fresh : m_used) {
            const auto holder = m_holders.find(fresh);
            if (!m_result.entry(fresh).folder && (holder == m_holders.end() || m_old.is_deleted(holder->second))) {
                going.emplace(m_result.details(fresh).size, fresh);
            }
        }
        for (const int number : all) {
            const PlannedEntry& planned = m_old.entry(number);
            if (planned.folder || planned.deleted || planned.on_drive == no_entry ||
                m_counterparts[index_of(number)] != no_entry) {
                continue;
            }
            // Of several equal ones the one that lies where it was seen.
            const auto [first, last] = going.equal_range(m_old.details(number).size);
            const auto at_seen_path = m_fresh_by_path.find(path_of(m_old.m_seen, planned.on_drive));
            auto equal = last;
            for (auto candidate = first; candidate != last; ++candidate) {
                const bool as_seen = at_seen_path != m_fresh_by_path.end() && candidate->second == at_seen_path->second;
                if ((as_seen || equal == last) && is_same_file(number, candidate->second, false)) {
                    equal = candidate;
                }
            }
            if (equal != last) {
                release(equal->second);
                use(number, equal->second);
                going.erase(equal);
            }
        }
    }

    // A song of the drive that was converted and copied while its original was still to go: the file at its wanted
    // place under its wanted name, with the source's time and not the original itself, is the converted copy, and the
    // original, where it is as it was marked, goes.
    void match_converted(int number) {
        const PlannedEntry& planned = m_old.entry(number);
        const int parent = number == top_entry ? no_entry : wanted_parent(number);
        if (!planned.conversion || planned.on_drive == no_entry || planned.deleted || parent == no_entry) {
            return;
        }
        const int copy = named(parent, name_key(m_old.name(number)));
        if (copy == no_entry) {
            return;
        }
        const DriveEntry& original = m_old.seen_entry(planned.on_drive);
        // One that waited in a work folder has the name it was listed under once a write brought it back.
        const std::string name = name_on_drive(m_result.seen_entry(copy));
        const bool is_original = (name == original.name || name == name_on_drive(original)) &&
                                 m_result.details(copy).size == original.size;
        if (m_used.contains(copy) || m_result.entry(copy).folder || is_original || was_there(copy) ||
            !is_within_a_step(m_old.details(number).modified, m_result.details(copy).modified)) {
            return;
        }
        use(number, copy);
        m_converted.insert(number);
        const int folder = m_counterparts[index_of(original.parent)];
        if (folder == no_entry) {
            return;
        }
        const auto left = m_fresh_by_path.find(path_of(m_result.m_seen, folder) / original.name);
        // Both times are of the drive: a song without a clock's date that was changed since is not the one converted.
        // One without a date stays beside its copy: every other file without one has its time too. So does one that had
        // its equal on the drive: folders that swap names may have swapped the two.
        if (left != m_fresh_by_path.end() && is_match(number, left->second, true) && original.modified >= first_time &&
            equal_files(m_old.m_seen, m_old_files, original).size() == 1) {
            m_used.insert(left->second);
            m_result.changeable(left->second).deleted = true;
            m_originals.emplace(left->second, copy);
        }
    }

    // Another program may have changed a song that stays and given it the name of a converted copy, its time kept: where
    // one of that time is found nowhere, the original stays too. So does what lies in its place and may be another song's
    // copy.
    void keep_originals_in_doubt(const std::vector<int>& all) {
        std::ranges::copy_if(all, std::back_inserter(m_songs_gone), [this](int number) { return is_song_gone(number); });
        std::vector<int> missing;
        std::ranges::copy_if(all, std::back_inserter(missing), [this](int number) {
            const PlannedEntry& planned = m_old.entry(number);
            return !planned.folder && !planned.deleted && planned.on_drive != no_entry && m_counterparts[index_of(number)] == no_entry;
        });
        for (const auto& [original, copy] : m_originals) {
            if (may_be_copy(original) ||
                std::ranges::any_of(missing, [&](int number) { return is_same_file(number, copy, true); })) {
                m_result.changeable(original).deleted = false;
            }
        }
    }

    // The files of a reading by size.
    using Files = std::map<std::uintmax_t, std::vector<int>>;
    static Files files_by_size(const DriveContents& contents) {
        Files files;
        for (std::size_t number = 0; number < contents.entries.size(); ++number) {
            if (!contents.entries[number].folder) {
                files[contents.entries[number].size].push_back(static_cast<int>(number));
            }
        }
        return files;
    }

    // Those of the size and the time.
    static std::vector<int> equal_files(const DriveContents& contents, const Files& files, const DriveEntry& file) {
        std::vector<int> equal;
        if (const auto found = files.find(file.size); found != files.end()) {
            std::ranges::copy_if(found->second, std::back_inserter(equal), [&](int number) {
                return is_within_a_step(contents.entries.at(static_cast<std::size_t>(number)).modified, file.modified);
            });
        }
        return equal;
    }

    // Whether the file of the fresh reading may be one that the old reading held, under whatever name (another program may
    // have given it this one), or a new one of the list: no converted copy. The folders of the two readings may have been
    // matched wrongly (two that swap names), so it is one unless each file it could be stands elsewhere, and the drive holds
    // no fewer equal ones beside it than it did: a song taken for converted would be deleted.
    // Where one was deleted elsewhere the copy is taken for it, and both the song and its copy stay: another program may
    // have moved that one here.
    [[nodiscard]] bool was_there(int fresh) {
        const DriveEntry& now = m_result.seen_entry(fresh);
        const std::vector<int> equal_before = equal_files(m_old.m_seen, m_old_files, now);
        const std::vector<int> equal_now = equal_files(m_result.m_seen, m_fresh_files, now);
        if (is_wanted_new(fresh)) {
            return true;
        }
        const bool one_is_missing = equal_now.size() <= equal_before.size();
        return std::ranges::any_of(equal_before, [&](int seen) {
            const auto stands_at = [&](int place) { return place != fresh && std::ranges::contains(equal_now, place); };
            const bool is_elsewhere =
                stands_at(seen_place(seen)) || (!m_old.is_deleted(seen) && stands_at(wanted_place(seen)));
            return one_is_missing || !is_elsewhere;
        });
    }

    // Whether a new file of the list is as large and as old.
    [[nodiscard]] bool is_wanted_new(int fresh) const {
        const auto [first, last] = m_new_files.equal_range(m_result.details(fresh).size);
        return std::any_of(first, last, [&](const auto& file) { return is_same_file(file.second, fresh, false); });
    }

    // A conversion carries over to a song still as it was marked; another file there keeps its own ending.
    void sort_out_conversions(const std::vector<int>& all) {
        for (const int number : all) {
            const PlannedEntry& wished = m_old.entry(number);
            const int counterpart = m_counterparts[index_of(number)];
            if (!wished.conversion || wished.on_drive == no_entry || counterpart == no_entry ||
                m_converted.contains(number)) {
                continue;
            }
            const bool as_marked = !m_result.entry(counterpart).deleted &&
                                   is_same_file(number, counterpart, false);
            if (as_marked) {
                m_carried.emplace(counterpart, wished.conversion->target);
            } else {
                m_unconverted_names.emplace(counterpart, with_own_ending(number, m_result.entry(counterpart).name));
            }
        }
    }

    // The paths the list wants, which is where a write that was stopped has put what it moved.
    void list_places(const std::vector<int>& all) {
        m_wanted_paths.resize(m_old.m_plan.size());
        for (const int number : all) {
            const PlannedEntry& planned = m_old.entry(number);
            if (number != top_entry) {
                m_wanted_paths[index_of(number)] = m_wanted_paths[index_of(planned.parent)] / planned.name;
            }
            if (!planned.folder && planned.on_drive == no_entry && !planned.conversion && !planned.deleted) {
                m_new_files.emplace(m_old.details(number).size, number);
            }
            if (planned.folder && planned.on_drive == no_entry) {
                m_new_folders.emplace(m_wanted_paths[index_of(number)], number);
            }
        }
    }

    // The entry of the fresh reading, where it is a folder that is still to be matched; else no_entry.
    [[nodiscard]] int open_folder(int fresh) const {
        return fresh != no_entry && m_result.entry(fresh).folder && !m_used.contains(fresh) ? fresh : no_entry;
    }

    // How much of what tells a folder another one holds: its files by name and size, then also by time, then its folders
    // by name. Between two that hold as much, the one is more like it that lacks less of what never leaves the folder,
    // then the one that holds less of anything else.
    struct Likeness {
        std::size_t by_size = 0;
        std::size_t by_time = 0;
        std::size_t folders = 0;
        std::size_t missing = 0;
        std::size_t strangers = 0;

        std::strong_ordering operator<=>(const Likeness& other) const {
            return std::tie(by_size, by_time, folders, other.missing, other.strangers) <=>
                   std::tie(other.by_size, other.by_time, other.folders, missing, strangers);
        }
        bool operator==(const Likeness&) const = default;
        Likeness& operator+=(const Likeness& inside) {
            by_size += inside.by_size;
            by_time += inside.by_time;
            folders += inside.folders;
            missing += inside.missing;
            strangers += inside.strangers;
            return *this;
        }
    };

    // What tells a folder: the entries it had, under their names then; those it is to have, under theirs; or both, under
    // either name. `settled` counts of both only those that tell the folder from a deleted one at its wanted place: not
    // what leaves it or goes, nor what is still to come from where it was.
    enum class Basis { seen, wanted, either, settled };

    [[nodiscard]] std::set<int> entries_telling(int folder, Basis basis) const {
        std::set<int> entries;
        if (basis != Basis::wanted && m_old.entry(folder).on_drive != no_entry) {
            const std::vector<int>& had = m_old.seen_entry(m_old.entry(folder).on_drive).children;
            entries.insert(had.begin(), had.end());
        }
        if (basis != Basis::seen) {
            std::ranges::copy_if(m_old.children(folder), std::inserter(entries, entries.end()),
                                 [this](int child) { return !m_old.is_deleted(child); });
        }
        return entries;
    }

    [[nodiscard]] bool stays_in(int entry, int folder) const {
        return m_old.entry(entry).parent == folder && !m_old.is_deleted(entry);
    }

    // An entry of the drive that was in the folder and stays in it.
    [[nodiscard]] bool never_leaves(int entry, int folder) const {
        const int on_drive = m_old.entry(entry).on_drive;
        return stays_in(entry, folder) && on_drive != no_entry && m_old.seen_entry(on_drive).parent == folder;
    }

    [[nodiscard]] bool is_settled(int entry, int folder) const {
        const int on_drive = m_old.entry(entry).on_drive;
        return never_leaves(entry, folder) ||
               (stays_in(entry, folder) &&
                (on_drive == no_entry || !m_fresh_by_path.contains(path_of(m_old.m_seen, on_drive))));
    }

    // A folder in it speaks by what that one holds in its turn, as the folders of two albums are often called the same.
    // NOLINTNEXTLINE(misc-no-recursion): as deep as the drive's folders
    [[nodiscard]] Likeness likeness(int folder, int fresh, Basis basis) const {
        std::map<std::string, int> held;
        for (const int child : m_result.seen_entry(fresh).children) {
            held.emplace(m_result.seen_entry(child).name, child);
        }
        std::set<int> known;
        Likeness like;
        for (const int entry : entries_telling(folder, basis)) {
            const PlannedEntry& planned = m_old.entry(entry);
            std::set<std::string> names;
            if (basis != Basis::wanted && planned.on_drive != no_entry) {
                names.insert(m_old.seen_entry(planned.on_drive).name);
            }
            if (basis != Basis::seen) {
                names.insert(planned.name);
            }
            Likeness best;
            bool is_there = false;
            for (const std::string& name : names) {
                const auto found = held.find(name);
                if (found == held.end() || m_result.entry(found->second).folder != planned.folder) {
                    continue;
                }
                Likeness here;
                if (planned.folder) {
                    here = likeness(entry, found->second, basis);
                    // A new folder of which nothing is there yet tells nothing by its name: a deleted one may have it.
                    const bool tells = basis != Basis::settled || planned.on_drive != no_entry || here.by_size > 0;
                    here.folders += tells ? 1 : 0;
                } else {
                    // A converted copy has its source's time, and is no file the drive held before.
                    const DriveEntry& now = m_result.seen_entry(found->second);
                    const bool copy = planned.conversion && name == planned.name && is_same_file(entry, found->second, true) &&
                                      equal_files(m_old.m_seen, m_old_files, now).empty();
                    if (!copy && now.size != m_old.details(entry).size) {
                        continue;
                    }
                    here.by_size = 1;
                    here.by_time = copy || is_same_file(entry, found->second, false) ? 1 : 0;
                }
                known.insert(found->second);
                best = is_there ? std::max(best, here) : here;
                is_there = true;
            }
            if (!is_there && basis != Basis::seen && basis != Basis::wanted && never_leaves(entry, folder)) {
                best.missing = 1;
            }
            if (basis != Basis::settled || is_settled(entry, folder)) {
                like += best;
            }
        }
        like.strangers += held.size() - known.size();
        return like;
    }

    // Whether the fresh folder is a new one, written there already, and not the one of the drive that was seen there:
    // what it holds is more like what the new one is to hold than what the other one held.
    [[nodiscard]] bool is_new_one(int new_folder, int seen_there, int fresh) const {
        return likeness(new_folder, fresh, Basis::wanted) > likeness(seen_there, fresh, Basis::seen);
    }

    // The new folder that was to replace a deleted one, when the fresh folder at its place is that one. Else no_entry.
    [[nodiscard]] int replacement(int number, int fresh) const {
        const auto replacing = m_new_folders.find(path_of(m_result.m_seen, fresh));
        return m_old.entry(number).deleted && replacing != m_new_folders.end() && is_new_one(replacing->second, number, fresh)
                   ? replacing->second
                   : no_entry;
    }

    // The entry that was seen where the fresh one is, in its folder, whatever that was called then, one marked for
    // deletion or one that stays; else no_entry.
    [[nodiscard]] int seen_at(int fresh, bool deleted) const {
        const DriveEntry& entry = m_result.seen_entry(fresh);
        const auto holder = m_holders.find(entry.parent);
        const int folder = holder == m_holders.end() ? no_entry : m_old.entry(holder->second).on_drive;
        if (folder == no_entry) {
            // Its folder goes too, or is not matched yet.
            const auto found = m_old_by_path.find(path_of(m_result.m_seen, fresh));
            return found != m_old_by_path.end() && m_old.is_deleted(found->second) == deleted ? found->second : no_entry;
        }
        const std::vector<int>& children = m_old.seen_entry(folder).children;
        const auto found = std::ranges::find_if(children, [this, &entry, deleted](int child) {
            return m_old.is_deleted(child) == deleted && m_old.seen_entry(child).name == entry.name;
        });
        return found == children.end() ? no_entry : *found;
    }

    // Whether the fresh folder at the wanted place of one that stays is the deleted one that was seen there: it holds
    // more of what that one held than of what the other had or is to have, new files too.
    [[nodiscard]] bool is_deleted_one(int number, int fresh) const {
        const int deleted = seen_at(fresh, true);
        if (deleted == no_entry || !m_old.entry(deleted).folder) {
            return false;
        }
        // Nothing is missing from a deleted one, so that does not tell the two apart.
        Likeness like = likeness(number, fresh, Basis::either);
        like.missing = 0;
        return likeness(deleted, fresh, Basis::seen) > like;
    }

    // A folder of the drive that stays and is not matched yet.
    [[nodiscard]] bool is_open(int number) const {
        const PlannedEntry& planned = m_old.entry(number);
        return planned.folder && planned.on_drive != no_entry && !m_old.is_deleted(number) &&
               m_counterparts[index_of(number)] == no_entry;
    }

    // Such a one that was seen where the fresh one is, else no_entry.
    [[nodiscard]] int open_folder_seen_at(int fresh) const {
        const int seen = seen_at(fresh, false);
        return seen != no_entry && is_open(seen) ? seen : no_entry;
    }

    // Such a one that is wanted where the fresh one is, else no_entry.
    [[nodiscard]] int open_folder_wanted_at(int fresh) const {
        const DriveEntry& entry = m_result.seen_entry(fresh);
        const auto holder = m_holders.find(entry.parent);
        if (holder == m_holders.end()) {
            return no_entry;
        }
        const std::vector<int>& children = m_old.children(holder->second);
        const auto found = std::ranges::find_if(
            children, [this, &entry](int child) { return m_old.entry(child).name == entry.name && is_open(child); });
        return found == children.end() ? no_entry : *found;
    }

    // Whether the fresh folder at the wanted place of one that is no longer where it was is that one, and not the one
    // that was seen there, deleted or not moved on yet.
    [[nodiscard]] bool has_come(int number, int at_target) const {
        const int other = open_folder_seen_at(at_target);
        return !is_deleted_one(number, at_target) &&
               (other == no_entry || other == number ||
                likeness(other, at_target, Basis::either) <= likeness(number, at_target, Basis::either));
    }

    // The folder at the old place of one that may have moved to `at_target` is not that one: it is less like it, or as
    // like, and a new folder was to take the place. Where the wanted place was a deleted folder's, which may be there
    // still, that new folder must be written there. One that stays and was where this one goes, and one that comes to
    // where it was, were moved as it was or stand where they stood, so what tells of them counts too.
    [[nodiscard]] bool has_moved(int number, int at_old_place, int at_target) {
        const bool replaces_deleted = seen_at(at_target, true) != no_entry;
        const Basis basis = replaces_deleted ? Basis::settled : Basis::either;
        Likeness like_old = likeness(number, at_old_place, basis);
        Likeness like_target = likeness(number, at_target, basis);
        const int seen_there = open_folder_seen_at(at_target);
        for (const int other : std::set<int>{seen_there, open_folder_wanted_at(at_old_place)}) {
            if (other == no_entry || other == number) {
                continue;
            }
            if (const int still_there = open_folder(seen_place(other)); still_there != no_entry) {
                like_old += likeness(other, still_there, basis);
            }
            if (const int moved = open_folder(wanted_place(other)); moved != no_entry) {
                like_target += likeness(other, moved, basis);
            }
        }
        const DriveEntry& seen = m_old.seen_entry(m_old.entry(number).on_drive);
        const auto replacing = m_new_folders.find(m_wanted_paths[index_of(seen.parent)] / seen.name);
        // No other folder was at the wanted place: what a new one at the old place may have taken from this one, which
        // stands there under the same path again, does not speak against the move.
        if (replacing != m_new_folders.end() && !replaces_deleted && seen_there == no_entry) {
            like_target += likeness(replacing->second, at_old_place, Basis::wanted);
        }
        if (like_target != like_old) {
            return like_target > like_old;
        }
        return replacing != m_new_folders.end() &&
               (!replaces_deleted || is_new_one(replacing->second, number, at_old_place));
    }

    // A folder of the drive is at its old place or, moved already, at the wanted one, which may hold a deleted folder
    // still; what is in them tells. A deleted folder was not moved.
    void match_folder(int number) {
        const int on_drive = m_old.entry(number).on_drive;
        if (!m_old.entry(number).folder || on_drive == no_entry || number == top_entry) {
            return;
        }
        const int at_old_place = open_folder(seen_place(number));
        const int at_target = m_old.is_deleted(number) ? no_entry : open_folder(wanted_place(number));
        int found = at_old_place;
        if (at_target != no_entry && at_old_place != at_target &&
            (at_old_place == no_entry ? has_come(number, at_target) : has_moved(number, at_old_place, at_target))) {
            found = at_target;
        }
        if (found == no_entry) {
            return;
        }
        // The new folder is that one, and the deleted one is gone.
        if (const int replacing = replacement(number, found); replacing != no_entry) {
            use(replacing, found);
        } else {
            use(number, found);
        }
    }

    // Each once the folder it was in is matched, as its old place is in that one, whatever that is called now: it may have
    // come out of one that stands behind it in the list. Last those whose folder is found nowhere, by their paths.
    void match_staying_folders(const std::vector<int>& all) {
        for (const bool with_folder_gone : {false, true}) {
            for (bool found = true; found;) {
                found = false;
                for (const int number : all) {
                    if (!is_open(number)) {
                        continue;
                    }
                    const int folder = m_old.seen_entry(m_old.entry(number).on_drive).parent;
                    if (with_folder_gone || m_old.is_deleted(folder) || m_counterparts[index_of(folder)] != no_entry) {
                        match_folder(number);
                        found = found || m_counterparts[index_of(number)] != no_entry;
                    }
                }
            }
        }
    }

    void match_at_old_place(int number, bool exact) {
        const int on_drive = m_old.entry(number).on_drive;
        if (m_counterparts[index_of(number)] != no_entry || on_drive == no_entry) {
            return;
        }
        // In the folder it was in, wherever that is now: an entry of the drive has its number there as its own.
        if (m_counterparts[index_of(m_old.seen_entry(on_drive).parent)] == no_entry) {
            return;
        }
        if (const int place = seen_place(number); place != no_entry && is_match(number, place, exact)) {
            use(number, place);
        }
    }

    // What was moved or copied already. A new file is only taken for one that is just as the copy would be.
    void match_at_target(int number, bool exact) {
        const int parent = wanted_parent(number);
        const bool is_new = m_old.entry(number).on_drive == no_entry;
        // What is deleted was not moved: another entry may be wanted under a name it was given before.
        if (m_counterparts[index_of(number)] != no_entry || parent == no_entry || (is_new && !exact) ||
            m_old.is_deleted(number)) {
            return;
        }
        if (const int place = wanted_place(number); place != no_entry && is_match(number, place, exact)) {
            use(number, place);
        }
    }

    // A song of the drive that a write could not convert stands where its copy was to stand, under the name that was to
    // have, with the song's own ending. After match_at_target(), as another file may be wanted under that name.
    void match_left_out(int number) {
        const PlannedEntry& planned = m_old.entry(number);
        const int parent = wanted_parent(number);
        if (!planned.conversion || planned.on_drive == no_entry || planned.deleted || parent == no_entry ||
            m_counterparts[index_of(number)] != no_entry) {
            return;
        }
        if (const int place = left_out_place(number); place != no_entry && is_match(number, place, true)) {
            use(number, place);
        }
    }

    [[nodiscard]] int left_out_place(int number) {
        const int parent = wanted_parent(number);
        const std::string name = with_own_ending(number, m_old.seen_entry(m_old.entry(number).on_drive).name);
        return parent == no_entry ? no_entry : named(parent, name_key(decoded(name)));
    }

    // The name the list gave a converted song, with the ending of another name.
    [[nodiscard]] std::string with_own_ending(int number, const std::string& own) const {
        return std::filesystem::path(m_old.entry(number).name).stem().string() + std::filesystem::path(own).extension().string();
    }

    std::map<QString, int>& names_on_drive(int folder) {
        return m_result.known_names(m_names_on_drive, folder);
    }

    // The folder each entry of the result is to stand in: where it is on the drive, or where it is wanted.
    void list_parents(const std::vector<int>& all) {
        m_parents.resize(m_result.m_plan.size());
        std::ranges::transform(m_result.m_plan, m_parents.begin(), &PlannedEntry::parent);
        for (const int number : all) {
            const int counterpart = m_counterparts[index_of(number)];
            if (number != top_entry && counterpart != no_entry && wanted_parent(number) != no_entry) {
                m_parents[index_of(counterpart)] = wanted_parent(number);
            }
        }
    }

    // What is marked for deletion is, as long as it is as it was marked: a file that is not what was seen is another one
    // now, and a folder in which something stays is not deleted, nor what lies in it that is not marked.
    void carry_deletions(const std::vector<int>& all) {
        list_wanted_there(all);
        for (const int number : all) {
            const int counterpart = m_counterparts[index_of(number)];
            const PlannedEntry& wished = m_old.entry(number);
            if (number == top_entry || counterpart == no_entry || wished.on_drive == no_entry || !wished.deleted) {
                continue;
            }
            // An entry with another drive mounted on it now cannot be deleted; its folders are kept with it below.
            const bool as_marked = !m_result.seen_entry(counterpart).other_drive &&
                                   (wished.folder || (is_same_file(number, counterpart, false) && !may_be_copy(counterpart) &&
                                                      !may_have_been_replaced(counterpart)));
            m_result.changeable(counterpart).deleted = as_marked;
        }
    }

    // Per entry of the drive the files that are to stay and are wanted in its place, as large and as old as it is, or
    // converted on their way and as old.
    void list_wanted_there(const std::vector<int>& all) {
        for (const int number : all) {
            const PlannedEntry& wished = m_old.entry(number);
            if (number == top_entry || wished.folder || m_old.is_deleted(number)) {
                continue;
            }
            if (const int place = wanted_place(number);
                place != no_entry && !m_result.entry(place).folder && is_same_file(number, place, wished.conversion.has_value())) {
                m_wanted_there.emplace(place, number);
            }
        }
    }

    // Whether one that is to stay may lie there by now, in the place of a deleted one: it is wanted there, and what lies in
    // its own place may be the one that is wanted there in its turn.
    [[nodiscard]] bool may_have_been_replaced(int fresh) const {
        const auto [first, last] = m_wanted_there.equal_range(fresh);
        return std::any_of(first, last, [this](const auto& wanted) {
            const int mover = wanted.second;
            const auto [next, end] = m_wanted_there.equal_range(m_counterparts[index_of(mover)]);
            return m_old.entry(mover).on_drive != no_entry &&
                   std::any_of(next, end, [mover](const auto& follower) { return follower.second != mover; });
        });
    }

    // A song that goes for its converted copy, as an earlier reading found it, goes only while that is there, as it was or
    // converted once more. Where the user marked the copy too, both go.
    void carry_replaced() {
        for (const auto& [original, copy] : m_originals) {
            if (m_result.is_deleted(original)) {
                m_result.m_replaced.emplace(original, copy);
            }
        }
        for (const auto& [original, copy] : m_old.m_replaced) {
            const int still_there = m_counterparts[index_of(original)];
            const int its_copy = m_counterparts[index_of(copy)];
            if (still_there == no_entry || !m_old.is_deleted(original) || m_old.is_deleted(copy)) {
                continue;
            }
            if (its_copy != no_entry && (m_converted.contains(copy) || is_same_file(copy, its_copy, false))) {
                m_result.m_replaced.emplace(still_there, its_copy);
            } else {
                m_result.changeable(still_there).deleted = false;
            }
        }
    }

    // A song to convert whose copy is not known and which is not sure to be there itself: in its place, where an equal new
    // file may have come, or where one that could not be converted is left.
    [[nodiscard]] bool is_song_gone(int number) {
        const PlannedEntry& song = m_old.entry(number);
        const int counterpart = m_counterparts[index_of(number)];
        if (!song.conversion || song.on_drive == no_entry || song.deleted || m_converted.contains(number)) {
            return false;
        }
        if (counterpart == no_entry || is_wanted_new(counterpart)) {
            return true;
        }
        const bool is_left_out = counterpart == left_out_place(number) && is_same_file(number, counterpart, false) &&
                                 equal_files(m_old.m_seen, m_old_files, m_old.seen_entry(song.on_drive)).size() == 1;
        return counterpart != seen_place(number) && !is_left_out;
    }

    // Whether the file may be the converted copy of a song that is gone, all there is of it: one that an earlier write made of
    // the same song, and that is marked for deletion, was as large and as old.
    [[nodiscard]] bool may_be_copy(int fresh) const {
        const auto ending = [](const std::string& name) { return std::filesystem::path(name).extension(); };
        return std::ranges::any_of(m_songs_gone, [&](int number) {
            return ending(m_old.entry(number).name) == ending(name_on_drive(m_result.seen_entry(fresh))) && is_same_file(number, fresh, true);
        });
    }

    void keep_folders_of_what_stays() {
        for (bool changed = true; changed;) {
            changed = false;
            for (std::size_t number = 1; number < m_parents.size(); ++number) {
                const int parent = m_parents[number];
                if (!m_result.entry(static_cast<int>(number)).deleted && m_result.entry(parent).deleted) {
                    m_result.changeable(parent).deleted = false;
                    changed = true;
                }
            }
        }
    }

    // The names the list gave to entries of the drive, and those of new ones that waited for them in a work folder.
    void list_given_names(const std::vector<int>& all) {
        for (const int number : all) {
            const int counterpart = m_counterparts[index_of(number)];
            const bool is_there = counterpart != no_entry && std::cmp_less(counterpart, m_result.m_seen.entries.size());
            if (number == top_entry || !is_there || (m_old.entry(number).on_drive == no_entry && !has_waited(counterpart))) {
                continue;
            }
            const auto unconverted = m_unconverted_names.find(counterpart);
            const std::string& name = unconverted != m_unconverted_names.end() ? unconverted->second : m_old.entry(number).name;
            if (name != m_result.entry(counterpart).name) {
                m_given.emplace(counterpart, name);
            }
        }
    }

    // As it is on the drive: names that stand side by side there may do so on.
    [[nodiscard]] bool is_in_place(int fresh) const {
        return m_parents[index_of(fresh)] == m_result.seen_entry(fresh).parent && !m_given.contains(fresh) &&
               !m_carried.contains(fresh);
    }

    // Of an entry whose wanted name another one holds: it keeps its own name, or, when it has that already, its own
    // place.
    void take_back_wish(int fresh) {
        m_carried.erase(fresh);
        if (m_given.erase(fresh) == 0 && m_parents[index_of(fresh)] != m_result.seen_entry(fresh).parent) {
            m_parents[index_of(fresh)] = m_result.seen_entry(fresh).parent;
            m_sent_back.insert(fresh);
        }
    }

    // The names of the drive's entries in each folder, a new one too: what goes takes none, and what is wanted elsewhere
    // leaves its own free. First come those that are in place, then those that keep their names, then those that were
    // given one. Of two of one name the later one loses a wish, and may then need a name that another was given, or a
    // folder that was to go, so this repeats until no name is held twice; each round takes a wish back for good.
    void settle_names() {
        for (bool settled = false; !settled;) {
            settled = true;
            keep_folders_of_what_stays();
            m_names_wanted.clear();
            std::vector<int> wishing;
            for (int fresh = 1; std::cmp_less(fresh, m_result.m_seen.entries.size()); ++fresh) {
                if (m_result.entry(fresh).deleted) {
                    continue;
                }
                if (is_in_place(fresh)) {
                    m_names_wanted[m_parents[index_of(fresh)]].insert(name_key(m_result.name(fresh)));
                } else {
                    wishing.push_back(fresh);
                }
            }
            std::ranges::stable_partition(wishing, [this](int fresh) { return !m_given.contains(fresh); });
            for (const int fresh : wishing) {
                const auto given = m_given.find(fresh);
                const QString name = given == m_given.end() ? m_result.name(fresh) : decoded(given->second);
                if (!m_names_wanted[m_parents[index_of(fresh)]].insert(name_key(name)).second) {
                    take_back_wish(fresh);
                    settled = false;
                }
            }
        }
    }

    void carry_names_and_conversions() {
        for (const auto& [fresh, name] : m_given) {
            m_result.set_entry(fresh, name, m_result.entry(fresh).deleted);
        }
        for (const auto& [fresh, target] : m_carried) {
            m_result.changeable(fresh).conversion = Conversion{target, default_settings(target)};
        }
    }

    // A new entry that is not on the drive yet stays new. One whose folder is gone is dropped.
    void keep_new(int number) {
        const PlannedEntry& planned = m_old.entry(number);
        const int parent = wanted_parent(number);
        if (planned.on_drive != no_entry || m_counterparts[index_of(number)] != no_entry) {
            return;
        }
        if (parent == no_entry) {
            if (!planned.deleted && m_old.entry(planned.parent).on_drive != no_entry) {
                m_dropped.append(m_old.name(number));
            }
            return;
        }
        m_result.m_plan.push_back({.name = planned.name,
                                   .folder = planned.folder,
                                   .source = planned.source,
                                   .parent = parent,
                                   .deleted = planned.deleted,
                                   .conversion = planned.conversion});
        m_result.m_details.push_back(m_old.details(number));
        m_counterparts[index_of(number)] = static_cast<int>(m_result.m_plan.size()) - 1;
    }

    // The new entries get names that those of the drive leave free.
    void name_new(const std::vector<int>& all) {
        for (const int number : all) {
            const int counterpart = m_counterparts[index_of(number)];
            if (counterpart == no_entry || std::cmp_less(counterpart, m_result.m_seen.entries.size()) ||
                m_result.is_deleted(counterpart)) {
                continue;
            }
            PlannedEntry& planned = m_result.changeable(counterpart);
            std::set<QString>& taken = m_names_wanted[planned.parent];
            const QString name = free_name(m_old.name(number), planned.folder, [&taken](const QString& candidate) {
                return taken.contains(name_key(candidate));
            });
            taken.insert(name_key(name));
            planned.name = QFile::encodeName(name).toStdString();
        }
    }

    const Arrangement& m_old;
    Arrangement m_result;
    std::map<std::filesystem::path, int> m_fresh_by_path;
    // The old reading's entries by path.
    std::map<std::filesystem::path, int> m_old_by_path;
    Files m_old_files;
    Files m_fresh_files;
    std::vector<std::filesystem::path> m_wanted_paths;
    // The paths new folders are wanted at, with their entries.
    std::map<std::filesystem::path, int> m_new_folders;
    // The files the list copies as they are, by size.
    std::multimap<std::uintmax_t, int> m_new_files;
    // The names of the new entries whose folder is gone.
    QStringList m_dropped;
    // Per old entry its entry in the result.
    std::vector<int> m_counterparts;
    std::set<int> m_used;
    // Per entry of the result the old one it is the counterpart of.
    std::map<int, int> m_holders;
    std::map<int, std::map<QString, int>> m_names_on_drive;
    // Entries that waited in a work folder, by the folder that is in and the name they waited under.
    std::map<std::pair<int, QString>, int> m_waiting;
    // Those of them that came there since the list was made: the name they are listed under is not theirs.
    std::set<int> m_listed_by_free_name;
    std::map<int, std::set<QString>> m_names_wanted;
    // Per entry of the drive the name the list gave it, as long as that is no other's.
    std::map<int, std::string> m_given;
    // Entries of the drive that stay where they are, as their names are taken where they were wanted.
    std::set<int> m_sent_back;
    // Per entry of the result the folder it is to stand in.
    std::vector<int> m_parents;
    // Old songs of the drive whose converted copies are their counterparts.
    std::set<int> m_converted;
    // Per entry of the drive those that are to stay and are wanted where it lies.
    std::multimap<int, int> m_wanted_there;
    // Those that may be gone, their copies not known.
    std::vector<int> m_songs_gone;
    // Per original on the drive that goes for its converted copy that copy.
    std::map<int, int> m_originals;
    // Per entry of the result the conversion it carries over.
    std::map<int, AudioFormat> m_carried;
    // Per entry of the result that was to be converted and is another file now: its wanted name with its own ending.
    std::map<int, std::string> m_unconverted_names;
};

Arrangement Arrangement::rebased(const DriveContents& fresh, bool* carried_over, QStringList* dropped) const {
    std::optional<Rebase> rebase;
    if (!m_plan.empty()) {
        rebase.emplace(*this, fresh);
    }
    std::optional<Arrangement> kept = rebase ? rebase->take() : Arrangement(fresh);
    if (carried_over != nullptr) {
        *carried_over = kept.has_value();
    }
    if (dropped != nullptr) {
        *dropped = rebase && kept ? rebase->dropped() : QStringList();
    }
    return kept ? std::move(*kept) : Arrangement(fresh);
}

} // namespace tidystick
