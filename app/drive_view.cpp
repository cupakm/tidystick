// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "drive_view.h"

#include "drive_texts.h"

#include <QDropEvent>
#include <QHeaderView>
#include <QItemSelection>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMenu>
#include <QResizeEvent>
#include <QSettings>
#include <QStandardItemModel>
#include <QStyledItemDelegate>
#include <QTimer>
#include <QToolTip>
#include <QValidator>
#include <QVariantList>

#include <utility>

#include <algorithm>
#include <cmath>

namespace tidystick {
namespace {

constexpr int open_after_milliseconds = 700;
// Titles arrive one file at a time while the tags are read: the widths follow them at most this often.
constexpr int widths_every_milliseconds = 100;
// Below this many average characters a name cannot be told apart: the list scrolls sideways instead.
constexpr int least_name_characters = 16;
// The header's order, next to the window's geometry.
constexpr QLatin1StringView header_state_key("window/list_header");
// The weights the user dragged the columns to, as shares of the list's width, beside the header's state.
constexpr QLatin1StringView weights_key("window/list_header_weights");
// How many columns the model had when the header's state was saved; none saved by 1.0, which had six.
constexpr QLatin1StringView column_count_key("window/list_header_columns");
constexpr int columns_of_version_1_0 = DriveModel::format_column;
// The largest share a dragged column may hold, whatever a hand-edited settings file says: a column wider than
// the list ten times over is no layout anyone dragged to.
constexpr double greatest_column_share = 10.0;

// A name is acceptable when the drive can hold it, so Enter takes no other; why it cannot is said as it is typed.
class NameValidator : public QValidator {
    Q_OBJECT

public:
    NameValidator(const Arrangement& arrangement, int entry, QObject* parent)
        : QValidator(parent), m_arrangement(arrangement), m_entry(entry) {}

    State validate(QString& input, int& /*position*/) const override {
        // The list may be another one by now, as an editor outlives it for a moment.
        if (std::cmp_greater_equal(m_entry, m_arrangement.plan().size())) {
            return Acceptable;
        }
        const NameProblem problem = input == m_arrangement.name(m_entry) ? NameProblem::none
                                                                         : m_arrangement.name_problem(m_entry, input);
        m_text = name_problem_text(problem);
        return problem == NameProblem::none ? Acceptable : Intermediate;
    }

    [[nodiscard]] const QString& text() const { return m_text; }

private:
    const Arrangement& m_arrangement;
    int m_entry;
    mutable QString m_text;
};

class NameDelegate : public QStyledItemDelegate {
    Q_OBJECT

public:
    NameDelegate(const DriveModel& model, QObject* parent) : QStyledItemDelegate(parent), m_model(model) {}

    QWidget* createEditor(QWidget* parent, const QStyleOptionViewItem& /*option*/, const QModelIndex& index) const override {
        auto* editor = new QLineEdit(parent);
        auto* validator = new NameValidator(m_model.arrangement(), DriveModel::entry_of(index), editor);
        editor->setValidator(validator);
        connect(editor, &QLineEdit::textChanged, editor, [editor, validator] {
            // The validator has judged the text by now.
            editor->setToolTip(validator->text());
            if (validator->text().isEmpty()) {
                QToolTip::hideText();
            } else {
                QToolTip::showText(editor->mapToGlobal(QPoint(0, editor->height())), validator->text(), editor);
            }
        });
        return editor;
    }

    void setEditorData(QWidget* editor, const QModelIndex& index) const override {
        auto* line = qobject_cast<QLineEdit*>(editor);
        line->setText(index.data(Qt::EditRole).toString());
        // Without the ending, which is what a name is usually changed for. The view selects it all once the editor is
        // open, so this comes after.
        const bool folder = m_model.arrangement().entry(DriveModel::entry_of(index)).folder;
        const qsizetype dot = line->text().lastIndexOf(u'.');
        if (!folder && dot > 0) {
            QTimer::singleShot(0, line, [line, dot] { line->setSelection(0, static_cast<int>(dot)); });
        }
    }

protected:
    // Enter takes a name only when the drive can hold it; the editor stays open for another. Tab goes nowhere: a name
    // is opened by F2 or the menu alone.
    bool eventFilter(QObject* object, QEvent* event) override {
        const auto* key = event->type() == QEvent::KeyPress ? dynamic_cast<const QKeyEvent*>(event) : nullptr;
        const auto* line = qobject_cast<QLineEdit*>(object);
        // Elsewhere is no reason to lose a name the drive cannot hold yet: it stays open, and a write waits for it.
        if (event->type() == QEvent::FocusOut && line != nullptr && !line->hasAcceptableInput() &&
            dynamic_cast<const QFocusEvent*>(event) != nullptr &&
            dynamic_cast<const QFocusEvent*>(event)->reason() != Qt::PopupFocusReason) {
            return true;
        }
        if (key != nullptr && (key->key() == Qt::Key_Tab || key->key() == Qt::Key_Backtab)) {
            return true;
        }
        if (key != nullptr && (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) && line != nullptr &&
            !line->hasAcceptableInput()) {
            return true;
        }
        return QStyledItemDelegate::eventFilter(object, event);
    }

private:
    const DriveModel& m_model;
};

} // namespace

DriveView::DriveView(DriveModel& model, QWidget* parent) : QTreeView(parent), m_model(model) {
    setModel(&model);
    setSelectionMode(ExtendedSelection);
    // Whole rows are chosen, so a drag can start from any column: the mime data takes the name column of each chosen
    // row.
    setSelectionBehavior(SelectRows);
    setAllColumnsShowFocus(true);
    setAlternatingRowColors(true);
    setUniformRowHeights(true);
    setDragDropMode(DragDrop);
    setDefaultDropAction(Qt::MoveAction);
    setDropIndicatorShown(true);
    setAutoExpandDelay(open_after_milliseconds);
    header()->setStretchLastSection(false);
    header()->setSectionsMovable(true);
    // Qt refuses to drag logical column 0 (the name) unless this is set.
    header()->setFirstSectionMovable(true);
    // The widths are shared by set_widths: Qt's stretch column gets what the others leave, which a folder of long
    // titles took from the names. A width the user drags to stays as it is.
    header()->setSectionResizeMode(QHeaderView::Interactive);
    restore_columns();
    header()->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(header(), &QHeaderView::customContextMenuRequested, this, [this](QPoint at) {
        QMenu menu(this);
        const QAction* reset = menu.addAction(tr("Reset columns"));
        if (menu.exec(header()->mapToGlobal(at)) == reset) {
            reset_columns();
        }
    });
    connect(header(), &QHeaderView::sectionMoved, this, [this] { save_columns(); });
    connect(header(), &QHeaderView::sectionResized, this, [this](int column, int /*old_size*/, int new_size) {
        const int width = viewport()->width();
        if (!m_setting_header && new_size > 0 && width > 0) {
            // The dragged width becomes the column's share of the list, so a wider window widens it with the rest.
            m_user_weights[column] = static_cast<double>(new_size) / width;
            save_columns();
        }
    });
    m_widths_timer.setSingleShot(true);
    m_widths_timer.setInterval(widths_every_milliseconds);
    connect(&m_widths_timer, &QTimer::timeout, this, &DriveView::set_widths);
    connect(&model, &QAbstractItemModel::dataChanged, this, &DriveView::widths_later);
    connect(&model, &QAbstractItemModel::layoutChanged, this, &DriveView::widths_later);
    connect(&model, &QAbstractItemModel::modelReset, this, &DriveView::widths_later);
    connect(&model, &QAbstractItemModel::rowsInserted, this, &DriveView::widths_later);
    connect(&model, &QAbstractItemModel::rowsRemoved, this, &DriveView::widths_later);
    connect(this, &QTreeView::expanded, this, &DriveView::widths_later);
    connect(this, &QTreeView::collapsed, this, &DriveView::widths_later);
    // Names are changed from the menus and F2, never by a stray click or key.
    setEditTriggers(NoEditTriggers);
    setItemDelegateForColumn(DriveModel::name_column, new NameDelegate(model, this));
}

void DriveView::rename(int entry) {
    edit(m_model.index_of(entry));
}

bool DriveView::finish_editing() {
    auto* editor = viewport()->findChild<QLineEdit*>();
    if (editor == nullptr) {
        return true;
    }
    if (!editor->hasAcceptableInput()) {
        // Why the drive cannot take the name is said at the editor again, and the editor takes the focus, so the name
        // is seen to and changed where it is typed. hasAcceptableInput() ran the validator, whose text says why.
        const auto* validator = qobject_cast<const NameValidator*>(editor->validator());
        if (validator != nullptr && !validator->text().isEmpty()) {
            editor->setToolTip(validator->text());
            QToolTip::showText(editor->mapToGlobal(QPoint(0, editor->height())), validator->text(), editor);
        }
        editor->setFocus();
        return false;
    }
    commitData(editor);
    closeEditor(editor, QAbstractItemDelegate::NoHint);
    return true;
}

std::vector<int> DriveView::chosen_entries() const {
    std::vector<int> chosen;
    for (const int entry : m_model.arrangement().shown_entries()) {
        if (entry != top_entry && selectionModel()->isSelected(m_model.index_of(entry))) {
            chosen.push_back(entry);
        }
    }
    return chosen;
}

QString DriveView::path(int entry) const {
    const Arrangement& arrangement = m_model.arrangement();
    QString path;
    for (int at = entry; at != top_entry; at = arrangement.entry(at).parent) {
        path.prepend(QStringLiteral("/") + arrangement.name(at));
    }
    return path;
}

QStringList DriveView::open_folders() const {
    QStringList paths;
    for (const int entry : m_model.arrangement().shown_entries()) {
        if (entry != top_entry && isExpanded(m_model.index_of(entry))) {
            paths.append(path(entry));
        }
    }
    return paths;
}

void DriveView::open_folders(const QStringList& paths) {
    for (const int entry : m_model.arrangement().shown_entries()) {
        if (entry != top_entry && paths.contains(path(entry))) {
            setExpanded(m_model.index_of(entry), true);
        }
    }
}

void DriveView::choose(const QList<int>& entries) {
    QItemSelection selection;
    for (const int entry : entries) {
        selection.select(m_model.index_of(entry), m_model.index_of(entry, DriveModel::column_count - 1));
    }
    selectionModel()->select(selection, QItemSelectionModel::ClearAndSelect);
    if (!entries.isEmpty()) {
        const QModelIndex first = m_model.index_of(entries.constFirst());
        selectionModel()->setCurrentIndex(first, QItemSelectionModel::NoUpdate);
        scrollTo(first);
    }
}

void DriveView::fit_columns() {
    const bool audio = m_model.arrangement().has_audio();
    // Showing a column makes Qt resize it to the default section size, which is no width the user dragged to.
    m_setting_header = true;
    for (const int column : {DriveModel::title_column, DriveModel::track_column, DriveModel::length_column,
                             DriveModel::format_column}) {
        setColumnHidden(column, !audio);
    }
    m_setting_header = false;
    widths_later();
}

std::vector<int> DriveView::share_widths(int width, const std::vector<int>& wanted, int name_column, int title_column,
                                         int least_name) {
    std::vector<int> widths = wanted;
    if (name_column < 0 || std::cmp_greater_equal(name_column, wanted.size())) {
        return widths;
    }
    int rest = width;
    for (std::size_t column = 0; column < wanted.size(); ++column) {
        if (std::cmp_not_equal(column, name_column) && std::cmp_not_equal(column, title_column)) {
            rest -= wanted[column];
        }
    }
    const bool has_title = title_column >= 0 && std::cmp_less(title_column, wanted.size());
    const int title_wanted = has_title ? wanted[static_cast<std::size_t>(title_column)] : 0;
    const int name_wanted = wanted[static_cast<std::size_t>(name_column)];
    const int title_least = std::max(0, static_cast<int>(rest * title_share));
    const int title = std::clamp(rest - name_wanted, std::min(title_least, title_wanted), title_wanted);
    widths[static_cast<std::size_t>(name_column)] = std::max(rest - title, least_name);
    if (has_title) {
        widths[static_cast<std::size_t>(title_column)] = title;
    }
    return widths;
}

void DriveView::widths_later() {
    // Not started again while it runs, so a steady stream of changes still shows.
    if (!m_widths_timer.isActive()) {
        m_widths_timer.start();
    }
}

void DriveView::restore_columns() {
    const QSettings settings;
    m_setting_header = true;
    if (restore_header(settings.value(header_state_key).toByteArray(),
                       settings.value(column_count_key, columns_of_version_1_0).toInt())) {
        const QVariantList weights = settings.value(weights_key).toList();
        for (const QVariant& one : weights) {
            // A hand-edited settings file may hold anything; only a real column and share are taken.
            const QVariantList pair = one.toList();
            if (pair.size() == 2) {
                const int column = pair[0].toInt();
                const double weight = pair[1].toDouble();
                if (column >= 0 && column < DriveModel::column_count && std::isfinite(weight) && weight > 0.0 &&
                    weight <= greatest_column_share) {
                    m_user_weights[column] = weight;
                }
            }
        }
    } else {
        place_columns(0);
    }
    m_setting_header = false;
}

bool DriveView::restore_header(const QByteArray& state, int saved_count) {
    if (state.isEmpty() || saved_count <= 0) {
        return false;
    }
    if (saved_count >= DriveModel::column_count) {
        return header()->restoreState(state);
    }
    // Qt's restoreState of fewer columns appends the others, but the header then saves a state it cannot read back:
    // the older state is read into a header of its own count, and its order and widths are taken over from there.
    QStandardItemModel old_columns(0, saved_count);
    QHeaderView old_header(Qt::Horizontal);
    old_header.setModel(&old_columns);
    if (!old_header.restoreState(state)) {
        return false;
    }
    for (int place = 0; place < saved_count; ++place) {
        const int column = old_header.logicalIndex(place);
        header()->moveSection(header()->visualIndex(column), place);
        // A hidden column has no width of its own; fit_columns shows or hides it.
        if (!old_header.isSectionHidden(column)) {
            header()->resizeSection(column, old_header.sectionSize(column));
        }
    }
    place_columns(saved_count);
    return true;
}

void DriveView::place_columns(int first) {
    for (std::size_t place = 0; place < default_order.size(); ++place) {
        const int column = default_order.at(place);
        if (column < first) {
            continue;
        }
        const int to = place == 0 ? 0 : header()->visualIndex(default_order.at(place - 1)) + 1;
        const int from = header()->visualIndex(column);
        // Moving to the right takes the column out first: the place behind its predecessor is one less.
        header()->moveSection(from, from < to ? to - 1 : to);
    }
}

void DriveView::reset_columns() {
    m_user_weights.clear();
    // The widths go automatic at once, and the saved header state is the automatic one, not the dragged one.
    set_widths();
    save_columns();
}

void DriveView::save_columns() {
    if (m_setting_header) {
        return;
    }
    QSettings settings;
    settings.setValue(header_state_key, header()->saveState());
    settings.setValue(column_count_key, static_cast<int>(DriveModel::column_count));
    QVariantList weights;
    weights.reserve(static_cast<qsizetype>(m_user_weights.size()));
    for (const auto& [column, weight] : m_user_weights) {
        // One item a pair: append() of a list would add its items, which 1.0 saved and could not read back.
        weights.append(QVariant(QVariantList{column, weight}));
    }
    settings.setValue(weights_key, weights);
}

void DriveView::set_widths() {
    std::vector<int> wanted(DriveModel::column_count, 0);
    for (int column = 0; column < DriveModel::column_count; ++column) {
        if (!isColumnHidden(column)) {
            wanted[static_cast<std::size_t>(column)] =
                std::max(header()->sectionSizeHint(column), sizeHintForColumn(column));
        }
    }
    // A weight the user dragged to is that share of the list's width now, whatever the window is wide, also where that
    // cuts what the column holds.
    const int width = viewport()->width();
    for (const auto& [column, weight] : m_user_weights) {
        if (!isColumnHidden(column)) {
            wanted[static_cast<std::size_t>(column)] =
                std::max(header()->minimumSectionSize(), static_cast<int>(std::lround(weight * width)));
        }
    }
    const int title_column = isColumnHidden(DriveModel::title_column) ? -1 : DriveModel::title_column;
    std::vector<int> widths = share_widths(width, wanted, DriveModel::name_column, title_column,
                                            fontMetrics().averageCharWidth() * least_name_characters);
    for (const auto& [column, weight] : m_user_weights) {
        if (!isColumnHidden(column)) {
            widths[static_cast<std::size_t>(column)] = wanted[static_cast<std::size_t>(column)];
        }
    }
    m_setting_header = true;
    for (int column = 0; column < DriveModel::column_count; ++column) {
        if (!isColumnHidden(column) && header()->sectionSize(column) != widths[static_cast<std::size_t>(column)]) {
            header()->resizeSection(column, widths[static_cast<std::size_t>(column)]);
        }
    }
    m_setting_header = false;
}

void DriveView::resizeEvent(QResizeEvent* event) {
    QTreeView::resizeEvent(event);
    widths_later();
}

void DriveView::changeEvent(QEvent* event) {
    QTreeView::changeEvent(event);
    if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange ||
        event->type() == QEvent::LanguageChange) {
        widths_later();
    }
}

bool DriveView::use_copy(QDropEvent& event) const {
    if (event.source() == this) {
        return true;
    }
    if (!event.possibleActions().testFlag(Qt::CopyAction)) {
        event.ignore();
        return false;
    }
    event.setDropAction(Qt::CopyAction);
    return true;
}

void DriveView::dragEnterEvent(QDragEnterEvent* event) {
    if (use_copy(*event)) {
        QTreeView::dragEnterEvent(event);
    }
}

void DriveView::dragMoveEvent(QDragMoveEvent* event) {
    if (use_copy(*event)) {
        QTreeView::dragMoveEvent(event);
        // Accepting takes the action the other program proposes.
        use_copy(*event);
    }
}

void DriveView::dropEvent(QDropEvent* event) {
    if (use_copy(*event)) {
        QTreeView::dropEvent(event);
        use_copy(*event);
    }
}

} // namespace tidystick

#include "drive_view.moc"
