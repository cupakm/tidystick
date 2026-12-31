// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "arrangement.h"

#include <QAbstractItemModel>
#include <QHash>
#include <QIcon>
#include <QList>
#include <QUndoStack>
#include <QUrl>

#include <filesystem>
#include <vector>

namespace tidystick {

// The list of a drive for a tree view. Every change goes through the undo stack; none touches the drive.
class DriveModel : public QAbstractItemModel {
    Q_OBJECT

public:
    // Plain numbers, as Qt takes columns. A column added later comes behind the others, so that a saved layout keeps
    // its columns' numbers; where it is shown is the view's (DriveView::default_order).
    // NOLINTNEXTLINE(cppcoreguidelines-use-enum-class)
    enum Column {
        name_column,
        mark_column,
        title_column,
        track_column,
        length_column,
        date_column,
        format_column,
        size_column,
        column_count
    };

    explicit DriveModel(QObject* parent = nullptr);

    [[nodiscard]] const Arrangement& arrangement() const { return m_arrangement; }
    // Another list, without a way back to the one before.
    void set_arrangement(Arrangement arrangement);
    // Whether they show that the song is in the format already that it was to be converted to; its row then changes by
    // update_marks().
    bool set_tags(int entry, const std::optional<AudioTags>& tags);
    void update_marks();
    // The window's one copy, read as it opens and as its own dialog does: the sizes in the list, the space text and the
    // write go by it, so what another window saves meanwhile does not part them.
    void set_conversion_settings(const ConversionSettings& settings);
    [[nodiscard]] const ConversionSettings& conversion_settings() const { return m_conversion_settings; }
    // Off while the drive is being written: nothing can be dragged or dropped.
    void set_editable(bool editable) { m_editable = editable; }
    [[nodiscard]] QUndoStack& undo_stack() { return m_undo_stack; }
    // Another for every list: entries' numbers of one mean nothing in the next.
    [[nodiscard]] quint64 list_number() const { return m_list_number; }
    // Another arrangement is being put in: the old one is going.
    [[nodiscard]] bool is_replacing() const { return m_replacing; }

    // The entry of an index, the top folder for an invalid one.
    [[nodiscard]] static int entry_of(const QModelIndex& index);
    [[nodiscard]] QModelIndex index_of(int entry, int column = name_column) const;

    void add(const Incoming& incoming, int folder, int row, DuplicatePolicy policy);
    void sort_entries(int folder, SortKey key);
    // Puts numbers before the names under the folder, or takes them off; tells what changed and what was left as it is.
    Arrangement::Numbered number_entries(int folder, Numbering how);
    // Marks the songs among the entries to be converted on their way; tells what was left out.
    Arrangement::Converted convert(const std::vector<int>& entries, AudioFormat target);
    // Marks for deletion what is on the drive, takes out of the list what is new.
    void delete_entries(const std::vector<int>& entries);
    void empty_trash();
    // False, and nothing changes, when the entry cannot have the name.
    bool rename(int entry, const QString& name);
    void move(const std::vector<int>& entries, int folder, int row);
    // Whether the entries stand side by side in one folder with room on that side; moves them one row there.
    [[nodiscard]] bool can_shift(const std::vector<int>& entries, int by) const;
    void shift(const std::vector<int>& entries, int by);

    // For the undo stack.
    void show(const Arrangement::Change& change, bool forward);

    [[nodiscard]] QModelIndex index(int row, int column, const QModelIndex& parent = {}) const override;
    [[nodiscard]] QModelIndex parent(const QModelIndex& index) const override;
    [[nodiscard]] int rowCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] int columnCount(const QModelIndex& parent = {}) const override;
    [[nodiscard]] QVariant data(const QModelIndex& index, int role) const override;
    [[nodiscard]] QVariant headerData(int section, Qt::Orientation orientation, int role) const override;
    [[nodiscard]] Qt::ItemFlags flags(const QModelIndex& index) const override;
    bool setData(const QModelIndex& index, const QVariant& value, int role) override;
    [[nodiscard]] Qt::DropActions supportedDropActions() const override;
    [[nodiscard]] Qt::DropActions supportedDragActions() const override;
    [[nodiscard]] QStringList mimeTypes() const override;
    [[nodiscard]] QMimeData* mimeData(const QModelIndexList& indexes) const override;
    [[nodiscard]] bool canDropMimeData(const QMimeData* data, Qt::DropAction action, int row, int column,
                                       const QModelIndex& parent) const override;
    bool dropMimeData(const QMimeData* data, Qt::DropAction action, int row, int column,
                      const QModelIndex& parent) override;

signals:
    // Something differs from the drive now, or no longer.
    void arrangement_changed();
    // Files from outside, to be collected and then added; row -1: behind the others.
    void urls_dropped(const QList<QUrl>& urls, int folder, int row);
    // The entries that just came or moved.
    void entries_placed(const QList<int>& entries);
    // Names that could not move: as the folder has such names already or cannot hold them, and as they, or a file in
    // them, would make the drive start a computer.
    void moves_refused(const QStringList& names_taken, const QStringList& boot_files);

private:
    void push(Arrangement::Change change, const QString& text, const QList<int>& placed);
    void set_children(int folder, const std::vector<int>& after);
    void take_rows(int folder, const std::vector<int>& after);
    void permute_rows(int folder, const std::vector<int>& after);
    void insert_rows(int folder, const std::vector<int>& after);
    void use_children(int folder, std::vector<int> children);
    void update_rows(int folder);
    // The marks and the sizes of all rows, once they may have changed.
    void show_marks();
    [[nodiscard]] QString text(int entry, int column) const;
    [[nodiscard]] QString tool_tip(int entry, int column) const;
    // What the conversion does to the song, said where its mark and format are.
    [[nodiscard]] QString conversion_tip(int entry, AudioFormat target) const;
    [[nodiscard]] QIcon icon(int entry, int column) const;
    // The folder and row of a drop.
    [[nodiscard]] std::pair<int, int> drop_place(int row, const QModelIndex& parent) const;
    [[nodiscard]] std::vector<int> dragged_entries(const QMimeData* data) const;

    Arrangement m_arrangement;
    ConversionSettings m_conversion_settings;
    QUndoStack m_undo_stack;
    // Per entry its row in its folder.
    std::vector<int> m_rows;
    bool m_editable = true;
    quint64 m_list_number = 0;
    bool m_replacing = false;
    mutable QHash<QString, QIcon> m_file_icons;
};

// What a mark is called in the list.
[[nodiscard]] QString mark_text(Mark mark);

} // namespace tidystick
