// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "drive_model.h"

#include "action_icons.h"
#include "drive_texts.h"
#include "theme_icon.h"

#include <QCoreApplication>
#include <QDataStream>
#include <QDateTime>
#include <QFile>
#include <QFont>
#include <QIODevice>
#include <QLocale>
#include <QMimeData>
#include <QMimeDatabase>
#include <QUndoCommand>
#include <QUrl>

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <utility>

namespace tidystick {
namespace {

constexpr int seconds_a_minute = 60;
constexpr int decimal = 10;

QString entries_type() {
    return QStringLiteral("application/x-tidystick-entries");
}

QString urls_type() {
    return QStringLiteral("text/uri-list");
}

class ChangeCommand : public QUndoCommand {
public:
    ChangeCommand(DriveModel& model, Arrangement::Change change, const QString& text)
        : QUndoCommand(text), m_model(model), m_change(std::move(change)) {}

    void redo() override { m_model.show(m_change, true); }
    void undo() override { m_model.show(m_change, false); }

private:
    DriveModel& m_model;
    Arrangement::Change m_change;
};

QString length_text(const AudioTags& tags) {
    if (!tags.length) {
        return {};
    }
    const auto seconds = tags.length->count();
    return QStringLiteral("%1:%2").arg(seconds / seconds_a_minute).arg(seconds % seconds_a_minute, 2, decimal, QChar(u'0'));
}

QString track_text(const AudioTags& tags) {
    if (tags.track == 0) {
        return {};
    }
    return tags.disc == 0 ? QString::number(tags.track) : QStringLiteral("%1-%2").arg(tags.disc).arg(tags.track);
}

} // namespace

QString mark_text(Mark mark) {
    switch (mark) {
    case Mark::added:
        return DriveModel::tr("New");
    case Mark::moved:
        return DriveModel::tr("Moved");
    case Mark::renamed:
        return DriveModel::tr("Renamed");
    case Mark::moved_renamed:
        return DriveModel::tr("Moved and renamed");
    case Mark::deleted:
        return DriveModel::tr("Deleted");
    case Mark::inside:
        return DriveModel::tr("Changed inside");
    case Mark::converted:
        return DriveModel::tr("Converted");
    case Mark::none:
        break;
    }
    return {};
}

DriveModel::DriveModel(QObject* parent) : QAbstractItemModel(parent) {}

void DriveModel::set_arrangement(Arrangement arrangement) {
    beginResetModel();
    ++m_list_number;
    m_replacing = true;
    m_undo_stack.clear();
    m_replacing = false;
    m_arrangement = std::move(arrangement);
    m_rows.assign(m_arrangement.plan().size(), 0);
    for (std::size_t entry = 0; entry < m_rows.size(); ++entry) {
        update_rows(static_cast<int>(entry));
    }
    endResetModel();
    emit arrangement_changed();
}

bool DriveModel::set_tags(int entry, const std::optional<AudioTags>& tags) {
    const bool was_converted = m_arrangement.conversion(entry).has_value();
    m_arrangement.set_tags(entry, tags);
    // The entry may have left the list while its tags were being read.
    const int parent = m_arrangement.entry(entry).parent;
    if (parent != no_entry && std::ranges::contains(m_arrangement.children(parent), entry)) {
        emit dataChanged(index_of(entry, title_column), index_of(entry, format_column));
        // A converted song's size is estimated by its length, and its folders' sizes with it.
        for (int at = m_arrangement.conversion(entry) ? entry : top_entry; at != top_entry;
             at = m_arrangement.entry(at).parent) {
            emit dataChanged(index_of(at, size_column), index_of(at, size_column));
        }
    }
    return was_converted && !m_arrangement.conversion(entry);
}

void DriveModel::update_marks() {
    m_arrangement.update_marks();
    show_marks();
    emit arrangement_changed();
}

void DriveModel::show_marks() {
    for (const int folder : m_arrangement.shown_entries()) {
        const int rows = rowCount(index_of(folder));
        if (rows > 0) {
            for (const int column : {mark_column, size_column}) {
                emit dataChanged(index(0, column, index_of(folder)), index(rows - 1, column, index_of(folder)));
            }
        }
    }
}

void DriveModel::set_conversion_settings(const ConversionSettings& settings) {
    m_conversion_settings = settings;
    for (const int folder : m_arrangement.shown_entries()) {
        if (const int rows = rowCount(index_of(folder)); rows > 0) {
            emit dataChanged(index(0, size_column, index_of(folder)), index(rows - 1, size_column, index_of(folder)));
        }
    }
}

int DriveModel::entry_of(const QModelIndex& index) {
    return index.isValid() ? static_cast<int>(index.internalId()) : top_entry;
}

QModelIndex DriveModel::index_of(int entry, int column) const {
    return entry == top_entry ? QModelIndex()
                              : createIndex(m_rows.at(static_cast<std::size_t>(entry)), column,
                                            static_cast<quintptr>(entry));
}

void DriveModel::update_rows(int folder) {
    int row = 0;
    for (const int child : m_arrangement.children(folder)) {
        m_rows.at(static_cast<std::size_t>(child)) = row++;
    }
}

// ---- Changes ----

void DriveModel::push(Arrangement::Change change, const QString& text, const QList<int>& placed) {
    if (change.empty()) {
        return;
    }
    // The stack owns the command.
    m_undo_stack.push(new ChangeCommand(*this, std::move(change), text)); // NOLINT(cppcoreguidelines-owning-memory)
    if (!placed.isEmpty()) {
        emit entries_placed(placed);
    }
}

void DriveModel::add(const Incoming& incoming, int folder, int row, DuplicatePolicy policy) {
    const std::size_t first_new = m_rows.size();
    Arrangement::Change change = m_arrangement.add(incoming, folder, row, policy);
    m_rows.resize(m_arrangement.plan().size());
    for (std::size_t entry = first_new; entry < m_rows.size(); ++entry) {
        update_rows(static_cast<int>(entry));
    }
    QList<int> placed;
    for (const Arrangement::FolderChange& one : change.folders) {
        const std::set<int> before(one.before.begin(), one.before.end());
        std::ranges::copy_if(one.after, std::back_inserter(placed),
                             [&before](int entry) { return !before.contains(entry); });
    }
    push(std::move(change), tr("Add"), placed);
}

void DriveModel::sort_entries(int folder, SortKey key) {
    push(m_arrangement.sort(folder, key), tr("Sort"), {});
}

Arrangement::Numbered DriveModel::number_entries(int folder, Numbering how) {
    Arrangement::Numbered numbered = m_arrangement.number(folder, how);
    push(numbered.change, how == Numbering::add ? tr("Number the names") : tr("Take the numbers off"), {});
    return numbered;
}

Arrangement::Converted DriveModel::convert(const std::vector<int>& entries, AudioFormat target) {
    Arrangement::Converted converted = m_arrangement.convert(entries, target);
    push(converted.change, tr("Convert to %1").arg(audio_format_name(target)), {});
    return converted;
}

void DriveModel::delete_entries(const std::vector<int>& entries) {
    push(m_arrangement.delete_entries(entries), tr("Delete"), {});
}

void DriveModel::empty_trash() {
    push(m_arrangement.empty_trash(), tr("Empty the trash"), {});
}

bool DriveModel::rename(int entry, const QString& name) {
    if (name == m_arrangement.name(entry)) {
        return true;
    }
    Arrangement::Change change = m_arrangement.rename(entry, name);
    if (change.empty()) {
        return false;
    }
    push(std::move(change), tr("Rename"), {entry});
    return true;
}

void DriveModel::move(const std::vector<int>& entries, int folder, int row) {
    Arrangement::Move move = m_arrangement.move(entries, folder, row);
    push(std::move(move.change), tr("Move"), QList<int>(entries.begin(), entries.end()));
    if (!move.name_taken.isEmpty() || !move.boot_files.isEmpty()) {
        emit moves_refused(move.name_taken, move.boot_files);
    }
}

bool DriveModel::can_shift(const std::vector<int>& entries, int by) const {
    if (entries.empty()) {
        return false;
    }
    const int folder = m_arrangement.entry(entries.front()).parent;
    std::vector<int> rows;
    for (const int entry : entries) {
        if (m_arrangement.entry(entry).parent != folder || !m_arrangement.can_move_or_rename(entry)) {
            return false;
        }
        rows.push_back(m_rows.at(static_cast<std::size_t>(entry)));
    }
    const auto [first, last] = std::ranges::minmax(rows);
    const bool side_by_side = last - first + 1 == static_cast<int>(rows.size());
    return side_by_side && first + by >= 0 && last + by < std::ssize(m_arrangement.children(folder));
}

void DriveModel::shift(const std::vector<int>& entries, int by) {
    if (!can_shift(entries, by)) {
        return;
    }
    std::vector<int> sorted = entries;
    std::ranges::sort(sorted, {}, [this](int entry) { return m_rows.at(static_cast<std::size_t>(entry)); });
    const int edge = m_rows.at(static_cast<std::size_t>(by < 0 ? sorted.front() : sorted.back()));
    move(sorted, m_arrangement.entry(sorted.front()).parent, by < 0 ? edge + by : edge + by + 1);
}

// Rows leave before others come: an entry that changes folders is never in two. No folder of a change hangs on an entry
// that the same change moves.
void DriveModel::show(const Arrangement::Change& change, bool forward) {
    const auto after = [forward](const Arrangement::FolderChange& one) -> const std::vector<int>& {
        return forward ? one.after : one.before;
    };
    for (const Arrangement::FolderChange& one : change.folders) {
        take_rows(one.folder, after(one));
    }
    for (const Arrangement::FolderChange& one : change.folders) {
        permute_rows(one.folder, after(one));
        insert_rows(one.folder, after(one));
    }
    for (const Arrangement::EntryChange& one : change.entries) {
        m_arrangement.set_entry(one.entry, forward ? one.name_after : one.name_before,
                                forward ? one.deleted_after : one.deleted_before,
                                forward ? one.numbered_after : one.numbered_before,
                                forward ? one.converted_after : one.converted_before);
    }
    m_arrangement.update_marks();
    // A name or a deletion changes how the whole row looks, a move only its mark and its folders' sizes: the full range
    // goes to the rows an entry change touched alone, the rest get the mark and size columns only, so an editor open on
    // another row keeps its text.
    show_marks();
    // The row that shows an entry's change: its own when it is shown, else its nearest shown ancestor's, as what is
    // in the trash is shown on the trash's row ("Trash (N)" and the "Emptied" mark). A row is hidden when a folder
    // above it is the trash, however deep.
    const auto hidden = [this](int entry) {
        for (int at = m_arrangement.entry(entry).parent; at != top_entry && at != no_entry;
             at = m_arrangement.entry(at).parent) {
            if (m_arrangement.is_trash(at)) {
                return true;
            }
        }
        return false;
    };
    std::set<int> whole_rows;
    for (const Arrangement::EntryChange& one : change.entries) {
        int shown = one.entry;
        while (shown != top_entry && shown != no_entry && hidden(shown)) {
            shown = m_arrangement.entry(shown).parent;
        }
        if (shown != top_entry && shown != no_entry) {
            const int parent = m_arrangement.entry(shown).parent;
            if (parent != no_entry && std::ranges::contains(m_arrangement.children(parent), shown)) {
                whole_rows.insert(shown);
            }
        }
    }
    for (const int entry : whole_rows) {
        const int folder = m_arrangement.entry(entry).parent;
        const int row = m_rows.at(static_cast<std::size_t>(entry));
        emit dataChanged(index(row, name_column, index_of(folder)), index(row, column_count - 1, index_of(folder)));
    }
    emit arrangement_changed();
}

void DriveModel::use_children(int folder, std::vector<int> children) {
    m_arrangement.set_children(folder, std::move(children));
    update_rows(folder);
}

// Runs of rows that the new list does not have, from the last one up.
void DriveModel::take_rows(int folder, const std::vector<int>& after) {
    const std::set<int> kept(after.begin(), after.end());
    std::vector<int> list = m_arrangement.children(folder);
    auto end = list.end();
    while (end != list.begin()) {
        auto first = end;
        while (first != list.begin() && !kept.contains(*std::prev(first))) {
            --first;
        }
        if (first == end) {
            --end;
            continue;
        }
        const auto row = static_cast<int>(first - list.begin());
        beginRemoveRows(index_of(folder), row, static_cast<int>(end - list.begin()) - 1);
        end = list.erase(first, end);
        use_children(folder, list);
        endRemoveRows();
    }
}

// The rows there are, in the order the new list has them.
void DriveModel::permute_rows(int folder, const std::vector<int>& after) {
    const std::vector<int> before = m_arrangement.children(folder);
    const std::set<int> here(before.begin(), before.end());
    std::vector<int> permuted;
    std::ranges::copy_if(after, std::back_inserter(permuted), [&here](int entry) { return here.contains(entry); });
    if (permuted == before) {
        return;
    }
    const QList<QPersistentModelIndex> parents{QPersistentModelIndex(index_of(folder))};
    emit layoutAboutToBeChanged(parents, VerticalSortHint);
    use_children(folder, std::move(permuted));
    const QModelIndexList persistent = persistentIndexList();
    for (const QModelIndex& old : persistent) {
        if (here.contains(entry_of(old))) {
            changePersistentIndex(old, index_of(entry_of(old), old.column()));
        }
    }
    emit layoutChanged(parents, VerticalSortHint);
}

void DriveModel::insert_rows(int folder, const std::vector<int>& after) {
    std::vector<int> list = m_arrangement.children(folder);
    for (std::size_t row = 0; row < after.size();) {
        std::size_t end = row;
        // Up to the entry that is here already.
        while (end < after.size() && (row >= list.size() || after[end] != list[row])) {
            ++end;
        }
        if (end == row) {
            ++row;
            continue;
        }
        beginInsertRows(index_of(folder), static_cast<int>(row), static_cast<int>(end) - 1);
        list.insert(list.begin() + static_cast<std::ptrdiff_t>(row), after.begin() + static_cast<std::ptrdiff_t>(row),
                    after.begin() + static_cast<std::ptrdiff_t>(end));
        use_children(folder, list);
        endInsertRows();
        row = end;
    }
}

// ---- What a view asks ----

QModelIndex DriveModel::index(int row, int column, const QModelIndex& parent) const {
    if (!hasIndex(row, column, parent)) {
        return {};
    }
    const int entry = m_arrangement.children(entry_of(parent)).at(static_cast<std::size_t>(row));
    return createIndex(row, column, static_cast<quintptr>(entry));
}

QModelIndex DriveModel::parent(const QModelIndex& index) const {
    if (!index.isValid()) {
        return {};
    }
    return index_of(m_arrangement.entry(entry_of(index)).parent);
}

int DriveModel::rowCount(const QModelIndex& parent) const {
    if (m_arrangement.plan().empty() || parent.column() > 0) {
        return 0;
    }
    const int folder = entry_of(parent);
    return m_arrangement.is_trash(folder) ? 0 : static_cast<int>(m_arrangement.children(folder).size());
}

int DriveModel::columnCount(const QModelIndex& /*parent*/) const {
    return column_count;
}

QString DriveModel::text(int entry, int column) const {
    const std::optional<AudioTags>& tags = m_arrangement.tags(entry);
    switch (column) {
    case name_column:
        return m_arrangement.is_trash(entry)
                   ? tr("Trash (%1)").arg(size_text(static_cast<qint64>(m_arrangement.bytes_in(entry))))
                   : m_arrangement.name(entry);
    case mark_column:
        // Its files are not shown, so what changes in it is that they go.
        return m_arrangement.is_trash(entry) && m_arrangement.mark(entry) == Mark::inside
                   ? tr("Emptied")
                   : mark_text(m_arrangement.mark(entry));
    case title_column:
        return tags ? tags->title : QString();
    case track_column:
        return tags ? track_text(*tags) : QString();
    case length_column:
        return tags ? length_text(*tags) : QString();
    case format_column: {
        const std::optional<AudioFormat> target = m_arrangement.conversion(entry);
        if (!target) {
            return tags ? audio_format_name(tags->format) : QString();
        }
        // Before and after; a source whose contents are not read yet shows its ending's format.
        const QString before = audio_format_name(m_arrangement.source_format(entry));
        return before.isEmpty() ? audio_format_name(*target)
                                : tr("%1 → %2", "the format before and after the conversion").arg(before, audio_format_name(*target));
    }
    case size_column:
        return file_size_text(m_arrangement.listed_size(entry, m_conversion_settings));
    case date_column:
        return m_arrangement.entry(entry).folder
                   ? QString()
                   : QLocale().toString(QDateTime::fromSecsSinceEpoch(m_arrangement.modified(entry)).date(),
                                        QLocale::ShortFormat);
    default:
        return {};
    }
}

QString DriveModel::tool_tip(int entry, int column) const {
    if (m_arrangement.is_trash(entry)) {
        return tr("Deleted files that still take up space here");
    }
    const PlannedEntry& planned = m_arrangement.entry(entry);
    if (const std::optional<AudioFormat> target = m_arrangement.conversion(entry);
        target && !planned.deleted && (column == mark_column || column == format_column)) {
        return conversion_tip(entry, *target);
    }
    if (column == mark_column && planned.on_drive != no_entry && !planned.deleted &&
        planned.name != m_arrangement.seen().entries.at(static_cast<std::size_t>(planned.on_drive)).name) {
        return tr("Still called “%1” on the stick or card")
            .arg(QFile::decodeName(m_arrangement.seen().entries.at(static_cast<std::size_t>(planned.on_drive)).name.c_str()));
    }
    if (const QString before = m_arrangement.name_before(entry); column == name_column && !before.isEmpty()) {
        return tr("Called “%1” on this computer; a stick or card cannot hold that name").arg(before);
    }
    return column == name_column || column == title_column ? text(entry, column) : QString();
}

QString DriveModel::conversion_tip(int entry, AudioFormat target) const {
    const QString format = audio_format_name(target);
    const PlannedEntry& planned = m_arrangement.entry(entry);
    QString tip = planned.on_drive == no_entry
                      ? tr("Converted to %1 on its way to the stick or card; the file on this computer stays as it is").arg(format)
                      : tr("Converted to %1 when written: the converted file takes the place of “%2”, which is deleted")
                            .arg(format, QFile::decodeName(m_arrangement.seen().entries.at(static_cast<std::size_t>(planned.on_drive)).name.c_str()));
    if (m_arrangement.loses_more(entry)) {
        tip += u'\n' + tr("Both formats are lossy: the file loses a little more of its sound.");
    }
    return tip;
}

QIcon DriveModel::icon(int entry, int column) const {
    if (column == mark_column) {
        // Every change state a drawing of its own, in its state colour: never the hue alone.
        return mark_icon(m_arrangement.mark(entry));
    }
    if (column != name_column) {
        return {};
    }
    if (m_arrangement.is_trash(entry)) {
        return themed_icon(QStringLiteral("user-trash"), QStyle::SP_TrashIcon);
    }
    if (m_arrangement.entry(entry).folder) {
        return themed_icon(QStringLiteral("folder"), QStyle::SP_DirIcon);
    }
    const QString name = m_arrangement.name(entry);
    // Keyed by the ending, so that a file named "mp3" does not give every ".mp3" file its icon; a name without an
    // ending shares the one fallback, cached under the empty ending.
    const QString ending = ending_of(name).toLower();
    QIcon& icon = m_file_icons[ending];
    if (icon.isNull()) {
        const QMimeType type = ending.isEmpty()
                                   ? QMimeDatabase().mimeTypeForName(QStringLiteral("application/octet-stream"))
                                   : QMimeDatabase().mimeTypeForFile(name, QMimeDatabase::MatchExtension);
        icon = QIcon::fromTheme(type.iconName());
        if (icon.isNull()) {
            icon = themed_icon(type.genericIconName(), QStyle::SP_FileIcon);
        }
    }
    return icon;
}

QVariant DriveModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid()) {
        return {};
    }
    const int entry = entry_of(index);
    switch (role) {
    case Qt::DisplayRole:
        return text(entry, index.column());
    case Qt::ToolTipRole:
        return plain_tool_tip(tool_tip(entry, index.column()));
    case Qt::DecorationRole:
        return icon(entry, index.column());
    // The Change column's word in its state's muted colour; the icon beside it is inked in the same colour, and the
    // word itself is the second cue, so no state is told by its hue alone.
    case Qt::ForegroundRole: {
        if (index.column() != mark_column) {
            return {};
        }
        const QColor colour = mark_colour(m_arrangement.mark(entry));
        return colour.isValid() ? QVariant(colour) : QVariant();
    }
    // The mark cell's own light tint of the state's colour, so the mark stands off the row ground.
    case Qt::BackgroundRole: {
        if (index.column() != mark_column) {
            return {};
        }
        const QColor background = mark_background(m_arrangement.mark(entry));
        return background.isValid() ? QVariant(background) : QVariant();
    }
    case Qt::EditRole:
        return index.column() == name_column ? QVariant(m_arrangement.name(entry)) : QVariant();
    // What goes is struck out, in the desktop's own text colour: a dimmed one would not be read before the write.
    case Qt::FontRole:
        if (m_arrangement.is_deleted(entry)) {
            QFont font;
            font.setStrikeOut(true);
            return font;
        }
        return {};
    case Qt::TextAlignmentRole:
        return index.column() == track_column || index.column() == length_column || index.column() == size_column
                   ? QVariant(Qt::AlignRight | Qt::AlignVCenter)
                   : QVariant();
    default:
        return {};
    }
}

QVariant DriveModel::headerData(int section, Qt::Orientation orientation, int role) const {
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole) {
        return {};
    }
    switch (section) {
    case name_column:
        return tr("Name");
    case mark_column:
        return tr("Change");
    case title_column:
        return tr("Title");
    case track_column:
        return tr("Track");
    case length_column:
        return tr("Length");
    case date_column:
        return tr("Date");
    case format_column:
        return tr("Format");
    case size_column:
        return tr("Size");
    default:
        return {};
    }
}

Qt::ItemFlags DriveModel::flags(const QModelIndex& index) const {
    const int entry = entry_of(index);
    if (!index.isValid()) {
        return m_editable && !m_arrangement.plan().empty() ? Qt::ItemIsDropEnabled : Qt::NoItemFlags;
    }
    Qt::ItemFlags flags = Qt::ItemIsEnabled | Qt::ItemIsSelectable;
    if (m_editable && m_arrangement.can_move_or_rename(entry)) {
        flags |= Qt::ItemIsDragEnabled;
        flags.setFlag(Qt::ItemIsEditable, index.column() == name_column);
    }
    flags.setFlag(Qt::ItemIsDropEnabled, m_editable && m_arrangement.takes_entries(entry));
    flags.setFlag(Qt::ItemNeverHasChildren, !m_arrangement.entry(entry).folder);
    return flags;
}

bool DriveModel::setData(const QModelIndex& index, const QVariant& value, int role) {
    return role == Qt::EditRole && index.isValid() && index.column() == name_column && m_editable &&
           rename(entry_of(index), value.toString());
}

// ---- Dragging ----

Qt::DropActions DriveModel::supportedDropActions() const {
    return Qt::CopyAction | Qt::MoveAction;
}

Qt::DropActions DriveModel::supportedDragActions() const {
    return Qt::MoveAction;
}

QStringList DriveModel::mimeTypes() const {
    return {entries_type(), urls_type()};
}

QMimeData* DriveModel::mimeData(const QModelIndexList& indexes) const {
    QByteArray bytes;
    QDataStream stream(&bytes, QIODevice::WriteOnly);
    // The list they belong to: another one, also a newer one of this window, has other numbers.
    stream << static_cast<quint64>(QCoreApplication::applicationPid())
           << static_cast<quint64>(reinterpret_cast<quintptr>(this)) // NOLINT(*-reinterpret-cast): only compared
           << m_list_number;
    std::vector<int> entries;
    for (const QModelIndex& index : indexes) {
        // Any column of a chosen row names the entry; the whole row is chosen.
        entries.push_back(entry_of(index));
    }
    // As they stand in the list, not as they were clicked; sorted, the copies of one row sit together. An index of
    // another list is left out: its entry is in no place here.
    std::map<int, int> places;
    for (const int entry : m_arrangement.shown_entries()) {
        places.emplace(entry, static_cast<int>(places.size()));
    }
    std::erase_if(entries, [&places](int entry) { return !places.contains(entry); });
    std::ranges::sort(entries, {}, [&places](int entry) { return places.at(entry); });
    const auto last = std::ranges::unique(entries).begin();
    entries.erase(last, entries.end());
    stream << QList<int>(entries.begin(), entries.end());
    auto* data = new QMimeData; // NOLINT(cppcoreguidelines-owning-memory): the drag owns it
    data->setData(entries_type(), bytes);
    return data;
}

std::vector<int> DriveModel::dragged_entries(const QMimeData* data) const {
    QDataStream stream(data->data(entries_type()));
    quint64 process = 0;
    quint64 model = 0;
    QList<int> entries;
    quint64 list_number = 0;
    stream >> process >> model >> list_number >> entries;
    const bool ours = stream.status() == QDataStream::Ok && list_number == m_list_number &&
                      std::cmp_equal(process, QCoreApplication::applicationPid()) &&
                      model == static_cast<quint64>(reinterpret_cast<quintptr>(this)); // NOLINT(*-reinterpret-cast)
    return ours ? std::vector<int>(entries.begin(), entries.end()) : std::vector<int>();
}

std::pair<int, int> DriveModel::drop_place(int row, const QModelIndex& parent) const {
    const int entry = entry_of(parent);
    // Dropped on a file itself, the place is in front of it: behind the first row there is no other way in front of
    // it when the row stands at the top of the list. Behind a row the view drops below it, on its parent.
    return m_arrangement.entry(entry).folder ? std::pair(entry, row)
                                             : std::pair(m_arrangement.entry(entry).parent, parent.row());
}

bool DriveModel::canDropMimeData(const QMimeData* data, Qt::DropAction /*action*/, int row, int /*column*/,
                                 const QModelIndex& parent) const {
    if (!m_editable || m_arrangement.plan().empty()) {
        return false;
    }
    const int folder = drop_place(row, parent).first;
    if (!m_arrangement.takes_entries(folder)) {
        return false;
    }
    if (data->hasFormat(entries_type())) {
        const std::vector<int> entries = dragged_entries(data);
        return !entries.empty() && std::ranges::none_of(entries, [this, folder](int entry) {
            return m_arrangement.is_within(folder, entry);
        });
    }
    return data->hasUrls();
}

bool DriveModel::dropMimeData(const QMimeData* data, Qt::DropAction action, int row, int column,
                              const QModelIndex& parent) {
    if (!canDropMimeData(data, action, row, column, parent)) {
        return false;
    }
    const auto [folder, place] = drop_place(row, parent);
    if (data->hasFormat(entries_type())) {
        move(dragged_entries(data), folder, place);
    } else {
        emit urls_dropped(data->urls(), folder, place);
    }
    return true;
}

} // namespace tidystick
