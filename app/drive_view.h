// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "drive_model.h"

#include <QTimer>
#include <QTreeView>

#include <array>
#include <map>
#include <vector>

namespace tidystick {

// The tree of a drive. Files dragged in from outside are always copied: another program asked to move would delete
// them before they are on the drive.
class DriveView : public QTreeView {
    Q_OBJECT

public:
    explicit DriveView(DriveModel& model, QWidget* parent = nullptr);

    // The chosen entries in the order of the list.
    [[nodiscard]] std::vector<int> chosen_entries() const;
    [[nodiscard]] QStringList open_folders() const;
    // Opens the folders that were open before another arrangement came, told by their paths.
    void open_folders(const QStringList& paths);
    void choose(const QList<int>& entries);
    // Shows what the list holds: no audio columns without audio.
    void fit_columns();
    // Back to the widths the contents ask for after columns were dragged; the order of the columns stays.
    void reset_columns();
    // The columns from left to right on fresh settings: the Change column first, the format and the size behind the
    // length.
    static constexpr std::array<int, DriveModel::column_count> default_order{
        DriveModel::mark_column,   DriveModel::name_column,   DriveModel::title_column, DriveModel::track_column,
        DriveModel::length_column, DriveModel::format_column, DriveModel::size_column,  DriveModel::date_column};
    // Of the room the short columns leave, the title keeps what it holds up to this share before the name gets the
    // rest.
    static constexpr double title_share = 0.4;
    // The width each shown column gets of the list's: the short columns what they hold, the title what it holds up to
    // title_share, then the name, then the title again; so that opening a folder of long titles never squeezes the
    // names. A hidden column wants 0; title_column is -1 when the title is hidden.
    [[nodiscard]] static std::vector<int> share_widths(int width, const std::vector<int>& wanted, int name_column,
                                                       int title_column, int least_name);
    // Opens the name of the entry for typing; the name is checked as it is typed.
    void rename(int entry);
    // Takes the name that is being typed, if there is one; false when the drive cannot hold it, which stays open.
    [[nodiscard]] bool finish_editing();

protected:
    void resizeEvent(QResizeEvent* event) override;
    void changeEvent(QEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;

private:
    // Refuses what may only be moved.
    bool use_copy(QDropEvent& event) const;
    [[nodiscard]] QString path(int entry) const;
    // Sets the widths a moment after a change: a sort or an opened folder changes many rows at once, and titles arrive
    // one by one.
    void widths_later();
    void set_widths();
    // The header's order and the weights the user dragged the columns to, kept in the settings next to the window's
    // geometry and read back on start; fresh settings take default_order. A column the saved order lacks, as it came
    // in a later version, goes behind the one default_order has before it, at the width it asks for.
    void restore_columns();
    // The saved state, of a header of `saved_count` columns; false when there is none or it cannot be read.
    [[nodiscard]] bool restore_header(const QByteArray& state, int saved_count);
    // Moves the columns from `first` on to their places in default_order.
    void place_columns(int first);
    void save_columns();

    DriveModel& m_model;
    QTimer m_widths_timer;
    // The columns whose width the user dragged to, as a share of the list's width: set_widths gives them that share of
    // whatever the window is now wide, so the columns scale with the window as the player's strip does.
    std::map<int, double> m_user_weights;
    // Set while the view itself changes the header, so its own changes are not taken for the user's.
    bool m_setting_header = false;
};

} // namespace tidystick
