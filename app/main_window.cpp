// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "main_window.h"

#include "about_dialog.h"
#include "action_icons.h"
#include "audio_preview.h"
#include "conversion_settings.h"
#include "drive_texts.h"
#include "info_dialog.h"
#include "prepare_dialog.h"
#include "rename_drive_dialog.h"
#include "theme_icon.h"
#include "user_manual.h"

#include <QAction>
#include <QCloseEvent>
#include <QComboBox>
#include <QFileDialog>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QSettings>
#include <QShortcut>
#include <QStackedWidget>
#include <QStyle>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

#include <sys/stat.h>

namespace tidystick {
namespace {

// The picture of a page that warns.
QIcon warning_icon() {
    return themed_icon(QStringLiteral("dialog-warning"), QStyle::SP_MessageBoxWarning);
}

namespace fs = std::filesystem;

constexpr int bar_steps = 1000;
// Characters, so that the window follows the desktop's font.
constexpr int window_width_characters = 110;
constexpr int window_height_lines = 30;
constexpr int space_bar_width_characters = 16;
// The drive selector's width: a longer name is cut, so that the toolbar never pushes its last buttons out of sight.
constexpr int drive_box_characters = 28;
// The free space's slot in the toolbar is as wide as its widest text with any of these sizes: 999,9 of each unit and
// what just under a 1000 of it rounds up to (1 000,0), the two widest forms each unit is written in (bytes to PB).
constexpr std::array widest_sizes_bytes{qint64{999}, qint64{999'900}, qint64{999'999}, qint64{999'900'000},
                                        qint64{999'999'999}, qint64{999'900'000'000}, qint64{999'999'999'999},
                                        qint64{999'900'000'000'000}, qint64{999'999'999'999'999},
                                        qint64{999'999'999'999'999'999}};
constexpr auto progress_interval = std::chrono::milliseconds(50);
constexpr std::size_t tags_a_batch = 32;
constexpr int large_icon_factor = 2;

constexpr QLatin1StringView geometry_key("window/geometry");
// The empty line between the paragraphs of one message or notice.
constexpr QLatin1StringView paragraph_break("\n\n");

fs::path path_of(const QString& name) {
    return QFile::encodeName(name).toStdString();
}

// What QProgressBar takes; a part of nothing is everything.
int steps_of(std::uintmax_t part, std::uintmax_t whole) {
    const double share = whole == 0 ? 1.0 : static_cast<double>(part) / static_cast<double>(whole);
    return static_cast<int>(std::clamp(share, 0.0, 1.0) * bar_steps);
}

QToolButton* button_for(QAction* action, QWidget* parent) {
    auto* button = new QToolButton(parent);
    button->setDefaultAction(action);
    button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    return button;
}

// The toolbar shows icons alone: an action's words, and its keys, are in its tooltip. A doubled '&' is a literal one.
QString tooltip_of(const QString& text, const QKeySequence& keys) {
    QString shown;
    shown.reserve(text.size());
    for (qsizetype at = 0; at < text.size(); ++at) {
        if (text[at] == u'&' && at + 1 < text.size() && text[at + 1] == u'&') {
            shown += u'&';
            ++at;
        } else if (text[at] != u'&') {
            shown += text[at];
        }
    }
    if (shown.endsWith(u'…')) {
        shown.chop(1);
    }
    return keys.isEmpty() ? shown : QStringLiteral("%1 (%2)").arg(shown, keys.toString(QKeySequence::NativeText));
}

std::vector<fs::path> paths_of(const QStringList& names) {
    std::vector<fs::path> paths;
    std::ranges::transform(names, std::back_inserter(paths), path_of);
    return paths;
}

// A hard disk is opened only when the user chooses it.
bool opens_itself(const Drive& drive) {
    return drive.kind != DriveKind::disk;
}

// Of two readings of the drive with one id. Another number alone may be the same medium, counted anew.
bool may_hold_another_medium(const Drive& before, const Drive& now) {
    return before.disk_sequence != now.disk_sequence || before.volume_id != now.volume_id;
}

// Whether the drive itself failed: then nobody knows what is on it, whatever the list shows. Any other failure is one of
// a wish, a file that could not be read say.
bool is_fault_of_drive(ErrorKind kind) {
    constexpr std::array faults{ErrorKind::drive_failed, ErrorKind::made_read_only, ErrorKind::locked,
                                ErrorKind::unreadable,   ErrorKind::drive_gone,     ErrorKind::stopped};
    return std::ranges::contains(faults, kind);
}

using TagBatch = std::vector<std::pair<int, std::optional<AudioTags>>>;

} // namespace

MainWindow::MainWindow(DriveSource& drives, QWidget* parent) : QMainWindow(parent), m_drives(drives) {
    make_actions();
    make_menus();
    make_toolbar();
    auto* content = new QWidget(this);
    auto* layout = new QVBoxLayout(content);
    m_pages = new QStackedWidget(content);
    m_pages->addWidget(make_message_page());
    m_pages->addWidget(make_list_page());
    layout->addWidget(m_pages, 1);
    layout->addWidget(make_progress());
    // Below everything, disabled while no audio file is chosen.
    m_preview = new AudioPreviewBar(content);
    m_preview->setObjectName(QStringLiteral("audioPreview"));
    layout->addWidget(m_preview);
    setCentralWidget(content);
    setWindowTitle(QStringLiteral("Tidystick"));

    fit_toolbar();
    settle_toolbar(0);
    const QFontMetrics metrics = fontMetrics();
    resize(metrics.averageCharWidth() * window_width_characters, metrics.lineSpacing() * window_height_lines);
    restoreGeometry(QSettings().value(geometry_key).toByteArray());

    connect(&m_model, &DriveModel::arrangement_changed, this, [this] {
        m_view->fit_columns();
        update_space();
        update_actions();
    });
    connect(&m_model, &DriveModel::entries_placed, this, [this](const QList<int>& entries) {
        if (!entries.isEmpty()) {
            m_view->setExpanded(m_model.index_of(m_model.arrangement().entry(entries.constFirst()).parent), true);
        }
        m_view->choose(entries);
    });
    connect(&m_model, &DriveModel::moves_refused, this, [this](const QStringList& names_taken,
                                                               const QStringList& boot_files) {
        QStringList texts;
        if (!names_taken.isEmpty()) {
            texts.append(tr("Not moved, as that folder has something of the same name, or cannot hold the name: %1")
                             .arg(names_text(names_taken)));
        }
        if (!boot_files.isEmpty()) {
            texts.append(tr("Not moved, as it would make this stick or card one that starts a computer: %1")
                             .arg(names_text(boot_files)));
        }
        show_notice(NoticeKind::information, texts.join(u'\n'));
    });
    connect(&m_model, &DriveModel::urls_dropped, this, [this](const QList<QUrl>& urls, int folder, int row) {
        QStringList names;
        for (const QUrl& url : urls) {
            if (url.isLocalFile()) {
                names.append(url.toLocalFile());
            }
        }
        QStringList notices;
        if (names.size() < urls.size()) {
            notices.append(tr("Some files are not on this computer. Copy them to it first, then add them."));
        }
        collect_files(paths_of(names), folder, row, notices);
    });
    connect(&m_drives, &DriveSource::changed, this, &MainWindow::update_drives);
    connect(&m_drives, &DriveSource::mounted, this, &MainWindow::drive_mounted);
    connect(&m_drives, &DriveSource::mount_failed, this, &MainWindow::drive_mount_failed);
    connect(&m_drives, &DriveSource::ejected, this, &MainWindow::drive_ejected);
    connect(&m_drives, &DriveSource::eject_failed, this, &MainWindow::drive_eject_failed);
    connect(&m_drives, &DriveSource::prepared, this, &MainWindow::drive_prepared);
    connect(&m_drives, &DriveSource::prepare_failed, this, &MainWindow::drive_prepare_failed);
    connect(&m_drives, &DriveSource::renamed, this, &MainWindow::drive_renamed);
    connect(&m_drives, &DriveSource::rename_failed, this, &MainWindow::drive_rename_failed);
    m_model.set_conversion_settings(read_conversion_settings());
    show_no_drive();
    update_drives();
}

// The members' destruction still signals.
MainWindow::~MainWindow() {
    m_preview->stop();
    // A name being typed is dropped, not written to the model that is going.
    m_view->setModel(nullptr);
    disconnect(&m_model.undo_stack(), nullptr, this, nullptr);
    disconnect(&m_model, nullptr, this, nullptr);
    disconnect(&m_drives, nullptr, this, nullptr);
}

// ---- The window's parts ----

void MainWindow::make_actions() {
    const auto make_with = [this](const QString& text, const QIcon& icon, const QKeySequence& keys, auto function) {
        auto* action = new QAction(icon, text, this);
        // A button's text: from Qt 6.11 on an action's own takes the "…" off, before it does not.
        action->setIconText(QString(text).remove(u'&'));
        action->setShortcut(keys);
        action->setToolTip(tooltip_of(text, keys));
        connect(action, &QAction::triggered, this, function);
        return action;
    };
    const auto make = [&make_with](const QString& text, const char* icon, const QKeySequence& keys, auto function) {
        return make_with(text, QIcon::fromTheme(QString::fromLatin1(icon)), keys, function);
    };
    m_write_action = make_with(tr("&Write"), action_icon(ActionIcon::write), Qt::CTRL | Qt::Key_Return,
                               [this] { write(); });
    m_eject_action = make_with(tr("&Eject"), action_icon(ActionIcon::eject), {}, [this] { eject_after_changes(); });
    m_read_again_action = make(tr("&Read again"), "view-refresh", QKeySequence::Refresh,
                               [this] { read_drive_again(); });
    m_prepare_action = make_with(tr("&Prepare for player…"), action_icon(ActionIcon::prepare), {}, [this] { prepare(); });
    // The label stays in layman's words; the tooltip names the action with its technical synonym, then says what it does.
    m_prepare_action->setToolTip(
        tr("Prepare for player (format): erases everything on it, formats it as FAT or exFAT, and makes it ready for a player"));
    m_rename_drive_action = make(tr("Re&name drive…"), "edit-rename", {}, [this] { rename_drive(); });
    m_info_action = make_with(tr("&Details of the stick or card…"), action_icon(ActionIcon::details), {},
                              [this] { show_info(); });
    m_info_action->setToolTip(tr("Details of the stick or card, for those who want to know more"));
    m_show_disks_action = make(tr("Show e&xternal hard disks"), "", {},
                               [this] { show_disks(m_show_disks_action->isChecked()); });
    m_show_disks_action->setCheckable(true);
    m_quit_action = make(tr("&Quit"), "application-exit", QKeySequence::Quit, [this] { close(); });
    m_add_files_action = make_with(tr("Add &files…"), action_icon(ActionIcon::add_files), QKeySequence::Open,
                                   [this] { add_files(); });
    m_add_folder_action = make_with(tr("Add f&older…"), action_icon(ActionIcon::add_folder), {}, [this] { add_folder(); });
    m_up_action = make_with(tr("Move u&p"), action_icon(ActionIcon::move_up), Qt::ALT | Qt::Key_Up,
                            [this] { m_model.shift(m_view->chosen_entries(), -1); });
    m_down_action = make_with(tr("Move &down"), action_icon(ActionIcon::move_down), Qt::ALT | Qt::Key_Down,
                              [this] { m_model.shift(m_view->chosen_entries(), 1); });
    // What it is called follows from what is chosen: update_actions.
    m_delete_action = make_with(tr("De&lete"), action_icon(ActionIcon::remove), QKeySequence::Delete,
                                [this] { m_model.delete_entries(m_view->chosen_entries()); });
    m_rename_action = make_with(tr("Re&name"), action_icon(ActionIcon::rename), Qt::Key_F2, [this] { rename_chosen(); });
    m_empty_trash_action = make_with(tr("Empty the &trash"), action_icon(ActionIcon::trash), {}, [this] {
        m_model.empty_trash();
        // The part of the notice that offers it is out of date now.
        renew_notice(NoticeAbout::drive);
    });
    m_empty_trash_action->setToolTip(tr("Removes the deleted files that still take up space here"));
    m_sort_name_action = make(tr("By &name"), "", {}, [this] { sort(SortKey::name); });
    m_sort_name_action->setToolTip(tr("2 before 10"));
    m_sort_track_action = make(tr("By track n&umber"), "", {}, [this] { sort(SortKey::track); });
    m_sort_track_action->setToolTip(tr("As the track numbers in the audio files say"));
    m_sort_date_action = make(tr("By &date"), "", {}, [this] { sort(SortKey::date); });
    m_sort_date_action->setToolTip(tr("The oldest first"));
    m_number_action = make(tr("Put &numbers before the names"), "", {}, [this] { number_names(Numbering::add); });
    m_number_action->setToolTip(tr("For players that go by the names, not by the order: 01, 02 … as the list stands"));
    m_unnumber_action = make(tr("Take the numbers &off"), "", {}, [this] { number_names(Numbering::remove); });
    m_unnumber_action->setToolTip(tr("Takes off the numbers that were put there, not those that belong to a name"));
    const std::array convert_texts{tr("To &MP3"), tr("To &AAC (.m4a)"), tr("To &Ogg Vorbis"), tr("To &FLAC"), tr("To &WAV"),
                                   tr("To A&LAC (.m4a)")};
    static_assert(convert_texts.size() == conversion_targets.size());
    for (std::size_t at = 0; at < conversion_targets.size(); ++at) {
        const AudioFormat target = conversion_targets.at(at);
        m_convert_actions.at(at) = make(convert_texts.at(at), "", {}, [this, target] { convert(target); });
    }
    m_convert_actions.at(std::ranges::find(conversion_targets, AudioFormat::alac) - conversion_targets.begin())
        ->setToolTip(tr("Lossless, for Apple devices"));
    m_conversion_settings_action = make(tr("Conversion &settings…"), "configure", {}, [this] { edit_conversion_settings(); });
    m_ffmpeg_missing_action = make(tr("Needs the program ffmpeg: install the package ffmpeg (on Fedora ffmpeg-free)"), "", {},
                                   [] {});
    m_ffmpeg_missing_action->setEnabled(false);
    m_about_action = make(tr("&About Tidystick"), "help-about", {}, [this] { show_about(); });
    m_manual_action = make(tr("&Manual"), "help-contents", QKeySequence::HelpContents,
                           [this] { manual::open_contents(this); });
    m_website_action = make(tr("&Website"), "applications-internet", {}, [this] { manual::open_website(this); });
    // Help > Manual opens the site's manual page; this item the site's home page.
    m_website_action->setToolTip(tr("The Tidystick website, opened in the browser"));
    m_manual_action->setObjectName(QStringLiteral("manualItem"));
    m_website_action->setObjectName(QStringLiteral("websiteItem"));

    m_undo_action = make_with(tr("&Undo"), action_icon(ActionIcon::undo), QKeySequence::Undo,
                              [this] { m_model.undo_stack().undo(); });
    m_redo_action = make_with(tr("&Redo"), action_icon(ActionIcon::redo), QKeySequence::Redo,
                              [this] { m_model.undo_stack().redo(); });
    connect(&m_model.undo_stack(), &QUndoStack::canUndoChanged, this, &MainWindow::update_actions);
    connect(&m_model.undo_stack(), &QUndoStack::canRedoChanged, this, &MainWindow::update_actions);
    // The tooltips name the step an Undo or a Redo would take; with none, the action's own words stay.
    const auto name_steps = [this] {
        const QUndoStack& stack = m_model.undo_stack();
        const auto tooltip = [](const QAction* action, const QString& step, const QString& named) {
            return tooltip_of(step.isEmpty() ? action->text() : named.arg(step), action->shortcut());
        };
        m_undo_action->setToolTip(tooltip(m_undo_action, stack.undoText(), tr("Undo: %1")));
        m_redo_action->setToolTip(tooltip(m_redo_action, stack.redoText(), tr("Redo: %1")));
    };
    connect(&m_model.undo_stack(), &QUndoStack::indexChanged, this, name_steps);
    // A name given to a file, or taken back, may make it one whose title is not read yet.
    connect(&m_model.undo_stack(), &QUndoStack::indexChanged, this, [this] {
        if (m_state != State::ready || m_model.is_replacing()) {
            return;
        }
        if (!has_changes()) {
            // What a write could not take was taken out of the list.
            settle_write_failure();
        }
        if (has_titles_to_ask()) {
            read_tags();
        }
    });
}

void MainWindow::make_menus() {
    QMenu* file = menuBar()->addMenu(tr("&File"));
    file->addActions({m_add_files_action, m_add_folder_action});
    file->addSeparator();
    file->addActions({m_read_again_action, m_write_action, m_eject_action});
    file->addSeparator();
    file->addAction(m_prepare_action);
    file->addAction(m_rename_drive_action);
    file->addAction(m_info_action);
    file->addSeparator();
    file->addAction(m_show_disks_action);
    file->addSeparator();
    file->addAction(m_quit_action);
    QMenu* edit = menuBar()->addMenu(tr("&Edit"));
    edit->addActions({m_undo_action, m_redo_action});
    edit->addSeparator();
    edit->addActions({m_up_action, m_down_action});
    edit->addSeparator();
    edit->addActions({m_rename_action, m_delete_action, m_empty_trash_action});
    edit->addSeparator();
    m_sort_menu = edit->addMenu(tr("&Sort"));
    m_sort_menu->addActions({m_sort_name_action, m_sort_track_action, m_sort_date_action});
    QMenu* numbers_menu = edit->addMenu(tr("Nu&mbers"));
    numbers_menu->addActions({m_number_action, m_unnumber_action});
    m_convert_menu = edit->addMenu(tr("Con&vert"));
    m_convert_menu->addAction(m_ffmpeg_missing_action);
    m_convert_menu->addActions({m_convert_actions.begin(), m_convert_actions.end()});
    m_convert_menu->addSeparator();
    m_convert_menu->addAction(m_conversion_settings_action);
    QMenu* help = menuBar()->addMenu(tr("&Help"));
    help->addAction(m_manual_action);
    help->addAction(m_website_action);
    help->addSeparator();
    help->addAction(m_about_action);
}

void MainWindow::make_toolbar() {
    auto* bar = addToolBar(tr("Toolbar"));
    bar->setObjectName(QStringLiteral("toolbar"));
    bar->setMovable(false);
    bar->setFloatable(false);
    // Nothing offers to hide it: it holds every button of the window.
    bar->setContextMenuPolicy(Qt::PreventContextMenu);
    bar->setToolButtonStyle(Qt::ToolButtonIconOnly);
    m_toolbar = bar;
    m_drive_box = new QComboBox(bar);
    m_drive_box->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_drive_box->setMinimumContentsLength(drive_box_characters);
    m_drive_box->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    m_drive_box->setPlaceholderText(tr("None"));
    m_drive_box->setToolTip(tr("Stick or card"));
    m_drive_box->setAccessibleName(m_drive_box->toolTip());
    // The label it had before the toolbar gave it its key, which stays.
    auto* drive_key = new QShortcut(QKeySequence::mnemonic(tr("&Stick or card:")), this);
    connect(drive_key, &QShortcut::activated, m_drive_box, [this] { m_drive_box->setFocus(Qt::ShortcutFocusReason); });
    bar->addWidget(m_drive_box);
    bar->addActions({m_info_action, m_prepare_action});
    bar->addSeparator();
    bar->addActions({m_add_files_action, m_add_folder_action});
    bar->addSeparator();
    bar->addActions({m_undo_action, m_redo_action});
    bar->addSeparator();
    // The menu's own action, so that the toolbar sizes and draws its button as the others.
    m_sort_menu->menuAction()->setIcon(action_icon(ActionIcon::sort));
    bar->addAction(m_sort_menu->menuAction());
    if (auto* sort_button = qobject_cast<QToolButton*>(bar->widgetForAction(m_sort_menu->menuAction()))) {
        sort_button->setPopupMode(QToolButton::InstantPopup);
    }
    // An action of its own, so that the Edit menu's Convert stays open for its settings while the button is greyed.
    m_convert_action = new QAction(action_icon(ActionIcon::convert), tr("Convert"), this);
    m_convert_action->setMenu(m_convert_menu);
    bar->addAction(m_convert_action);
    if (auto* convert_button = qobject_cast<QToolButton*>(bar->widgetForAction(m_convert_action))) {
        convert_button->setPopupMode(QToolButton::InstantPopup);
    }
    bar->addSeparator();
    bar->addActions({m_rename_action, m_delete_action, m_up_action, m_down_action, m_empty_trash_action});
    auto* gap = new QWidget(bar);
    gap->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    bar->addWidget(gap);
    // The free space in a slot of a fixed width, its parts hidden in it: the toolbar keeps its width whatever it says.
    m_space_slot = new QWidget(bar);
    auto* space_layout = new QHBoxLayout(m_space_slot);
    space_layout->setContentsMargins({});
    m_space = new QLabel(m_space_slot);
    m_space->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_space_bar = new QProgressBar(m_space_slot);
    m_space_bar->setRange(0, bar_steps);
    m_space_bar->setTextVisible(false);
    m_space_bar->setAccessibleName(tr("Space in use"));
    space_layout->addWidget(m_space, 1);
    space_layout->addWidget(m_space_bar);
    bar->addWidget(m_space_slot);
    bar->addSeparator();
    bar->addActions({m_write_action, m_eject_action});
    connect(m_drive_box, &QComboBox::activated, this, [this](int row) {
        const QString id = m_drive_box->itemData(row).toString();
        const bool again = id == m_drive.id && m_state != State::done && m_state != State::unusable;
        if (!again && may_drop_changes(tr("Open the other stick or card without writing these changes?"))) {
            choose_drive(id);
        }
        update_drives();
    });
}

QWidget* MainWindow::make_message_page() {
    constexpr int space_above = 1;
    constexpr int space_below = 2;
    constexpr int text_share = 3;
    m_message_page = new QWidget(this);
    m_message_page->setObjectName(QStringLiteral("message"));
    auto* layout = new QVBoxLayout(m_message_page);
    m_message_icon = new QLabel(m_message_page);
    m_message_icon->setObjectName(QStringLiteral("messageIcon"));
    m_message_icon->setAlignment(Qt::AlignCenter);
    m_message_title = new QLabel(m_message_page);
    m_message_title->setAlignment(Qt::AlignCenter);
    m_message_title->setTextFormat(Qt::PlainText);
    QFont font = m_message_title->font();
    font.setBold(true);
    m_message_title->setFont(font);
    m_message_text = new QLabel(m_message_page);
    m_message_text->setAlignment(Qt::AlignHCenter | Qt::AlignTop);
    m_message_text->setWordWrap(true);
    m_message_text->setTextFormat(Qt::PlainText);
    layout->addStretch(space_above);
    layout->addWidget(m_message_icon);
    layout->addWidget(m_message_title);
    // The middle of the page: lines as long as a sentence reads well, as high as they need.
    auto* text_row = new QHBoxLayout;
    text_row->addStretch(1);
    text_row->addWidget(m_message_text, text_share);
    text_row->addStretch(1);
    layout->addLayout(text_row);
    m_message_button = button_for(m_read_again_action, m_message_page);
    layout->addWidget(m_message_button, 0, Qt::AlignHCenter);
    m_message_prepare = button_for(m_prepare_action, m_message_page);
    layout->addWidget(m_message_prepare, 0, Qt::AlignHCenter);
    layout->addStretch(space_below);
    return m_message_page;
}

QWidget* MainWindow::make_list_page() {
    m_list_page = new QWidget(this);
    auto* layout = new QVBoxLayout(m_list_page);
    layout->setContentsMargins({});
    m_notice = new QFrame(m_list_page);
    m_notice->setFrameStyle(QFrame::StyledPanel | QFrame::Plain);
    auto* notice_layout = new QHBoxLayout(m_notice);
    m_notice_icon = new QLabel(m_notice);
    m_notice_text = new QLabel(m_notice);
    m_notice_text->setWordWrap(true);
    m_notice_text->setTextFormat(Qt::PlainText);
    auto* close = new QToolButton(m_notice);
    close->setIcon(QIcon::fromTheme(QStringLiteral("window-close"), style()->standardIcon(QStyle::SP_DialogCloseButton)));
    close->setAutoRaise(true);
    close->setToolTip(tr("Close this message"));
    close->setAccessibleName(close->toolTip());
    connect(close, &QToolButton::clicked, this, &MainWindow::hide_notice);
    notice_layout->addWidget(m_notice_icon, 0, Qt::AlignTop);
    notice_layout->addWidget(m_notice_text, 1);
    notice_layout->addWidget(close, 0, Qt::AlignTop);
    m_notice->hide();
    m_view = new DriveView(m_model, m_list_page);
    m_view->setAccessibleName(tr("Files on the stick or card"));
    m_view->setContextMenuPolicy(Qt::NoContextMenu);
    connect(m_view->selectionModel(), &QItemSelectionModel::selectionChanged, this, &MainWindow::update_actions);
    m_hint = new QLabel(tr("Nothing is on it yet. Drag files and folders into the list."), m_list_page);
    m_hint->setAlignment(Qt::AlignCenter);
    layout->addWidget(m_notice);
    layout->addWidget(m_view, 1);
    layout->addWidget(m_hint);
    return m_list_page;
}

QWidget* MainWindow::make_progress() {
    m_progress_row = new QWidget(this);
    auto* layout = new QHBoxLayout(m_progress_row);
    layout->setContentsMargins({});
    auto* column = new QVBoxLayout;
    m_progress_text = new QLabel(m_progress_row);
    m_progress_text->setTextFormat(Qt::PlainText);
    // A long file name is cut by the window, it never widens it.
    m_progress_text->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_progress = new QProgressBar(m_progress_row);
    m_progress->setObjectName(QStringLiteral("progress"));
    m_stop = new QPushButton(QIcon::fromTheme(QStringLiteral("process-stop")), tr("Stop"), m_progress_row);
    connect(m_stop, &QPushButton::clicked, this, [this] {
        m_stop->setEnabled(false);
        m_background.request_stop();
    });
    column->addWidget(m_progress_text);
    column->addWidget(m_progress);
    layout->addLayout(column, 1);
    layout->addWidget(m_stop, 0, Qt::AlignBottom);
    return m_progress_row;
}

// ---- What is shown ----

void MainWindow::set_state(State state) {
    m_state = state;
    const bool working = is_working();
    // What is there stays in sight while it is counted.
    if (state != State::looking) {
        const bool list = (working && state != State::preparing && state != State::renaming) || state == State::ready;
        m_pages->setCurrentWidget(list ? m_list_page : m_message_page);
    }
    m_progress_row->setVisible(working);
    m_model.set_editable(state == State::ready);
    m_drive_box->setEnabled(!working && m_drive_box->count() > 0);
    if (working) {
        m_progress->setRange(0, 0);
        m_stop->setEnabled(state != State::ejecting && state != State::preparing && state != State::renaming);
        m_progress_text->setText(state == State::collecting  ? tr("Looking at the files…")
                                 : state == State::ejecting  ? tr("Making it safe to unplug. Do not unplug it yet…")
                                 : state == State::preparing ? tr("Preparing it for the player. Do not unplug it yet…")
                                 : state == State::renaming  ? tr("Renaming it. Do not unplug it yet…")
                                                             : tr("Looking at the stick or card…"));
    }
    update_space();
    update_actions();
}

void MainWindow::fit_toolbar() {
    const QFontMetrics metrics = m_space->fontMetrics();
    int widest = 0;
    for (const qint64 bytes : widest_sizes_bytes) {
        const QString size = size_text(bytes);
        for (const QString& text : {tr("%1 of %2 free").arg(size, size), tr("The new files are %1 too large").arg(size),
                                    tr("%1 free after writing").arg(size)}) {
            widest = std::max(widest, metrics.horizontalAdvance(text));
        }
    }
    const int gap = metrics.averageCharWidth();
    const int bar = metrics.averageCharWidth() * space_bar_width_characters;
    m_space->setMinimumWidth(widest);
    m_space_bar->setFixedWidth(bar);
    m_space_slot->layout()->setSpacing(gap);
    m_space_slot->setFixedWidth(widest + gap + bar);
    // A toolbar too narrow for its buttons hides the last of them, Eject among them, in a menu of its own;
    // its minimum counts in the window's.
    m_toolbar->setMinimumWidth(0);
    m_toolbar->setMinimumWidth(m_toolbar->sizeHint().width());
}

// The hint moves with the layout (the drive box's contents, the space slot's text); follow it until the layout has
// settled, a bounded number of passes.
void MainWindow::settle_toolbar(int pass) {
    constexpr int settle_passes = 20;
    if (m_toolbar == nullptr || pass >= settle_passes ||
        m_toolbar->sizeHint().width() == m_toolbar->minimumWidth()) {
        return;
    }
    QTimer::singleShot(0, this, [this, pass] {
        if (m_toolbar == nullptr) {
            return;
        }
        if (m_toolbar->sizeHint().width() != m_toolbar->minimumWidth()) {
            m_toolbar->setMinimumWidth(0);
            m_toolbar->setMinimumWidth(m_toolbar->sizeHint().width());
            settle_toolbar(pass + 1);
        }
    });
}

bool MainWindow::is_working() const {
    return m_state == State::collecting || m_state == State::looking || m_state == State::preparing ||
           m_state == State::renaming || m_state == State::writing || m_state == State::ejecting;
}

bool MainWindow::has_changes() const {
    return m_model.arrangement().differs_from_drive();
}

void MainWindow::update_actions() {
    const bool ready = m_state == State::ready;
    const Arrangement& arrangement = m_model.arrangement();
    const std::vector<int> chosen = ready ? m_view->chosen_entries() : std::vector<int>();
    const bool changes = ready && (has_changes() || arrangement.seen().unfinished);
    // One reading of the drives, shared by every question below.
    const QList<Drive> list = listed_drives();
    const auto found = [&list](const QString& id) { return find_in(list, id); };
    m_show_disks_action->setEnabled(!is_working());
    m_write_action->setEnabled(changes);
    m_eject_action->setEnabled(ready || (m_state == State::unusable && found(m_drive.id)));
    m_read_again_action->setEnabled(ready || (m_state == State::unusable && found(m_drive.id)));
    m_add_files_action->setEnabled(ready);
    m_add_folder_action->setEnabled(ready);
    m_up_action->setEnabled(m_model.can_shift(chosen, -1));
    m_down_action->setEnabled(m_model.can_shift(chosen, 1));
    // New files only are taken out of the list, with nothing to be asked; the others are deleted from the drive.
    const bool takes_out = !chosen.empty() && !arrangement.take_out(chosen).empty();
    // Without a button, so its icon text stays.
    m_delete_action->setText(takes_out ? tr("Take out of the &list") : tr("De&lete"));
    m_delete_action->setToolTip(tooltip_of(m_delete_action->text(), m_delete_action->shortcut()));
    m_delete_action->setEnabled(!chosen.empty() && !arrangement.delete_entries(chosen).empty());
    m_rename_action->setEnabled(chosen.size() == 1 && !arrangement.is_trash(chosen.front()) &&
                                !arrangement.is_deleted(chosen.front()));
    m_empty_trash_action->setEnabled(ready && arrangement.has_trash_to_empty());
    m_undo_action->setEnabled(ready && m_model.undo_stack().canUndo());
    m_redo_action->setEnabled(ready && m_model.undo_stack().canRedo());
    const bool something = ready && m_model.rowCount() > 0;
    m_sort_name_action->setEnabled(something);
    m_sort_date_action->setEnabled(something);
    m_number_action->setEnabled(something);
    m_unnumber_action->setEnabled(something);
    m_sort_track_action->setEnabled(something && m_tags_read && arrangement.has_audio());
    m_hint->setVisible(ready && m_model.rowCount() == 0);
    m_prepare_action->setEnabled(can_prepare(list));
    m_rename_drive_action->setEnabled(can_rename_drive(list));
    m_info_action->setEnabled(can_show_info(list));
    m_message_prepare->setVisible(m_state == State::unusable && can_prepare(list));
    // A drive that is locked stays so however often it is read.
    const bool locked = m_drive.state == DriveState::locked || m_has_boot_files;
    m_message_button->setVisible(m_read_again_action->isEnabled() && !(locked && can_prepare(list)));
    const int folder = folder_to_sort();
    const QString sort_text = folder == top_entry ? tr("Sort everything") : tr("Sort “%1”").arg(arrangement.name(folder));
    // The button's words; the Edit menu keeps "Sort".
    m_sort_menu->menuAction()->setIconText(sort_text);
    m_sort_menu->menuAction()->setToolTip(plain_tool_tip(sort_text));
    m_sort_menu->menuAction()->setEnabled(std::ranges::any_of(m_sort_menu->actions(), &QAction::isEnabled));
    const bool ffmpeg = can_convert();
    const bool songs = ready && arrangement.has_songs(chosen);
    m_ffmpeg_missing_action->setVisible(!ffmpeg);
    for (QAction* action : m_convert_actions) {
        action->setEnabled(ffmpeg && songs);
    }
    m_convert_action->setEnabled(ffmpeg && songs);
    m_convert_action->setToolTip(ffmpeg ? tr("Convert the chosen audio files to another format")
                                        : tr("Convert: needs the program ffmpeg, in the package ffmpeg (on Fedora ffmpeg-free)"));
    update_preview(chosen);
}

void MainWindow::update_preview(const std::vector<int>& chosen) {
    const Arrangement& arrangement = m_model.arrangement();
    if (m_state == State::ready && chosen.size() == 1 && arrangement.is_audio(chosen.front())) {
        const int entry = chosen.front();
        const std::filesystem::path source = arrangement.readable_path(entry, path_of(m_mount_point));
        const std::optional<AudioTags>& tags = arrangement.tags(entry);
        // The title the file says about itself, else its name.
        const QString title = tags && !tags->title.isEmpty() ? tags->title : arrangement.name(entry);
        m_preview->preview(source, title);
    } else {
        m_preview->stop();
    }
}

void MainWindow::update_space() {
    const bool shown = m_state == State::ready || is_working();
    m_space->setVisible(shown);
    m_space_bar->setVisible(shown);
    if (!shown) {
        return;
    }
    // Asked on no thread of the window's: it can take seconds, and keeps the drive in use meanwhile.
    m_space_bar->setVisible(m_drive.free_space.has_value());
    if (!m_drive.free_space) {
        m_space->clear();
        return;
    }
    const qint64 total = m_drive.part_size;
    const qint64 free = *m_drive.free_space;
    const auto added = static_cast<qint64>(m_model.arrangement().bytes_to_copy(read_conversion_settings()));
    // What goes is deleted before what comes, but for a file replaced by one of its name: the room it takes is there for
    // the new files only once they are copied, and counts for the space left at the end alone.
    const auto freed = static_cast<qint64>(m_model.arrangement().bytes_to_delete());
    const auto freed_first = static_cast<qint64>(m_model.arrangement().bytes_to_delete_first());
    QString text = tr("%1 of %2 free").arg(size_text(free), size_text(total));
    if (added > free + freed_first) {
        text = tr("The new files are %1 too large").arg(size_text(added - free - freed_first));
    } else if (added > 0 || freed > 0) {
        text = tr("%1 free after writing").arg(size_text(free + freed - added));
    }
    m_space->setText(text);
    m_space_bar->setValue(steps_of(static_cast<std::uintmax_t>(std::max<qint64>(0, total - free - freed + added)),
                                   static_cast<std::uintmax_t>(total)));
}

void MainWindow::show_message(const QIcon& icon, const QString& title, const QString& text) {
    const int size = style()->pixelMetric(QStyle::PM_MessageBoxIconSize, nullptr, this) * large_icon_factor;
    m_message_icon->setPixmap(icon.pixmap(QSize(size, size), devicePixelRatio()));
    m_message_title->setText(title);
    m_message_text->setText(text);
}

void MainWindow::show_unusable(const QIcon& icon, const QString& title, const QString& text) {
    m_offers_prepare = false;
    m_waits_for_service = false;
    set_state(State::unusable);
    const QString notice = std::exchange(m_notice_after_opening, {});
    // Files the list could not take, until it is there to say so itself.
    const bool not_added = std::ranges::contains(m_told_with_list, NoticeAbout::adding, &NoticePart::about);
    show_message(icon, title, (notice.isEmpty() ? QString() : notice + paragraph_break) + text +
                                  (not_added ? paragraph_break + not_added_text() : QString()));
}

void MainWindow::offer_prepare_if_damaged(const Error& error) {
    m_offers_prepare = error.kind == ErrorKind::damaged_name || error.kind == ErrorKind::damaged_folder;
    update_actions();
}

void MainWindow::show_locked(const QString& reason) {
    // Marks the locked page drops are said to be not written.
    const bool marks_dropped = has_changes();
    m_model.set_arrangement({});
    // Why a write ended half way comes first: the reason may follow from it, as with a drive the kernel locks after it.
    QString text = m_write_failure.isEmpty() || reason.contains(m_write_failure)
                       ? reason
                       : m_write_failure + paragraph_break + reason;
    if (!m_drive.write_protected) {
        text += paragraph_break + tr("Or prepare this one for the player, which erases everything on it.");
    }
    if (marks_dropped && !text.contains(marks_not_written_text())) {
        text += paragraph_break + marks_not_written_text();
    }
    show_unusable(QIcon::fromTheme(QStringLiteral("object-locked"), drive_icon(m_drive)), left_title(), text);
    m_offers_prepare = true;
    update_actions();
}

QString MainWindow::marks_not_written_text() const {
    return m_write_failure.isEmpty() ? tr("The marked changes were not written.")
                                     : tr("Not everything that was marked is written.");
}

void MainWindow::settle_write_failure() {
    if (!m_drive_failed && !m_model.arrangement().seen().unfinished) {
        m_write_failure.clear();
    }
}

void MainWindow::forget_writes() {
    m_wrote = false;
    m_changed_drive = false;
    m_drive_failed = false;
    m_write_failure.clear();
    m_told_with_list.clear();
}

QString MainWindow::left_title() const {
    return (m_write_failure.isEmpty() ? tr("%1 is left as it is") : tr("%1 was not written to the end"))
        .arg(drive_name(m_drive));
}

void MainWindow::show_notice(NoticeKind kind, const QString& text, NoticeAbout about) {
    // A notice that is already up is added to, not replaced, only between a write and its read-back: the warnings
    // before a write stay beside its outcome. Otherwise a new notice replaces it.
    show_notice_parts({{.about = about, .kind = kind, .text = text}}, m_notice_appends);
}

void MainWindow::show_notice_parts(const QList<NoticePart>& parts, bool append) {
    if (!append || !m_notice->isVisible()) {
        m_notice_parts.clear();
    }
    for (const NoticePart& part : parts) {
        // One already in it is not added again, so a warning repeated on a re-read does not grow the notice.
        if (std::ranges::none_of(m_notice_parts, [&part](const NoticePart& told) { return told.text.contains(part.text); })) {
            m_notice_parts.append(part);
        }
    }
    draw_notice();
}

void MainWindow::draw_notice() {
    QStringList texts;
    for (const NoticePart& part : std::as_const(m_notice_parts)) {
        texts.append(part.text);
    }
    const bool warns = std::ranges::contains(m_notice_parts, NoticeKind::warning, &NoticePart::kind);
    const auto standard = warns ? QStyle::SP_MessageBoxWarning : QStyle::SP_MessageBoxInformation;
    const int size = style()->pixelMetric(QStyle::PM_SmallIconSize, nullptr, this);
    m_notice_icon->setPixmap(style()->standardIcon(standard, nullptr, this).pixmap(QSize(size, size), devicePixelRatio()));
    m_notice_text->setText(texts.join(paragraph_break));
    m_notice->show();
}

void MainWindow::renew_notice(NoticeAbout about) {
    if (!m_notice->isVisible()) {
        return;
    }
    const auto of_drive = std::ranges::find(std::as_const(m_notice_parts), NoticeAbout::drive, &NoticePart::about);
    const qsizetype place = of_drive - m_notice_parts.cbegin();
    const bool told_of_drive = place < m_notice_parts.size();
    const auto is_out_of_date = [about](const NoticePart& part) {
        return part.about == about || part.about == NoticeAbout::drive;
    };
    if (m_notice_parts.removeIf(is_out_of_date) == 0) {
        return;
    }
    if (const auto warnings = drive_warnings()) {
        // Where they stood; a command's own notice had taken their place otherwise.
        m_notice_parts.insert(told_of_drive ? std::min(place, m_notice_parts.size()) : 0, *warnings);
    }
    if (m_notice_parts.isEmpty()) {
        hide_notice();
    } else {
        draw_notice();
    }
}

void MainWindow::notice_after_opening(NoticeKind kind, const QString& text) {
    m_kind_after_opening = kind;
    m_notice_after_opening = text;
}

void MainWindow::hide_notice() {
    m_notice_parts.clear();
    m_notice->hide();
}

void MainWindow::tell(NoticeKind kind, const QString& text) {
    // Its one button, OK, comes by itself.
    QMessageBox box(kind == NoticeKind::warning ? QMessageBox::Warning : QMessageBox::Information, windowTitle(), text,
                    QMessageBox::NoButton, this);
    box.setTextFormat(Qt::PlainText);
    box.exec();
}

// What calls for a warning first, then the rest.
std::optional<MainWindow::NoticePart> MainWindow::drive_warnings() const {
    QStringList texts = warnings(m_drive, m_model.arrangement());
    const bool warn = !texts.isEmpty();
    if (m_model.arrangement().seen().unfinished) {
        texts.prepend(tr("An earlier write to it was interrupted. “Write” finishes it."));
    }
    if (const QString parts = parts_text(m_drive); !parts.isEmpty()) {
        texts.append(parts);
    }
    if (const std::uintmax_t trash = m_model.arrangement().trash_bytes(); trash > 0) {
        texts.append(tr("Deleted files that you cannot see here still take up %1. “Empty the trash” in the Edit menu "
                        "removes them.")
                         .arg(size_text(static_cast<qint64>(trash))));
    }
    if (texts.isEmpty()) {
        return std::nullopt;
    }
    return NoticePart{.about = NoticeAbout::drive,
                      .kind = warn ? NoticeKind::warning : NoticeKind::information,
                      .text = texts.join(u'\n')};
}

// ---- Drives ----

QList<Drive> MainWindow::listed_drives() const {
    QList<Drive> list = m_drives.list();
    if (!m_shows_disks) {
        list.removeIf([](const Drive& drive) { return drive.kind == DriveKind::disk; });
    }
    return list;
}

void MainWindow::show_disks(bool shown) {
    if (!shown && m_drive.kind == DriveKind::disk) {
        if (!may_drop_changes(tr("Hide this hard disk without writing them?"))) {
            m_show_disks_action->setChecked(true);
            return;
        }
        // It may have become another drive meanwhile.
        if (m_drive.kind == DriveKind::disk) {
            m_model.set_arrangement({});
        }
    }
    m_shows_disks = shown;
    update_drives();
}

std::optional<Drive> MainWindow::find_in(const QList<Drive>& list, const QString& id) {
    const auto found = std::ranges::find(list, id, &Drive::id);
    return found == list.end() ? std::nullopt : std::optional(*found);
}

std::optional<Drive> MainWindow::find_drive(const QString& id) const {
    return find_in(listed_drives(), id);
}

void MainWindow::update_drives() {
    if (m_drives.service() == DriveService::missing) {
        m_cut_off_openings.unite(m_mounting);
    }
    const QList<Drive> list = listed_drives();
    // Refilled only when what it shows differs, so a change does not clear the selector and build it anew.
    QStringList known_ids;
    QStringList known;
    for (int row = 0; row < m_drive_box->count(); ++row) {
        known_ids.append(m_drive_box->itemData(row).toString());
        known.append(m_drive_box->itemData(row).toString() + u'\n' + m_drive_box->itemText(row));
    }
    QStringList shown;
    for (const Drive& drive : list) {
        shown.append(drive.id + u'\n' + drive_name(drive));
    }
    if (known != shown) {
        m_drive_box->clear();
        for (const Drive& drive : list) {
            m_drive_box->addItem(drive_icon(drive), drive_name(drive), drive.id);
        }
    }
    m_drive_box->setCurrentIndex(m_state == State::no_drive ? -1 : m_drive_box->findData(m_drive.id));
    m_drive_box->setEnabled(!is_working() && !list.isEmpty());
    if (is_working()) {
        return;
    }
    const auto now = find_in(list, m_drive.id);
    const auto is_new = [&](const Drive& drive) { return opens_itself(drive) && !known_ids.contains(drive.id); };
    auto plugged_in = std::ranges::find_if(list, [&is_new](const Drive& drive) {
        return is_new(drive) && drive.state != DriveState::locked;
    });
    if (plugged_in == list.end()) {
        plugged_in = std::ranges::find_if(list, is_new);
    }
    if (m_state == State::no_drive || m_state == State::done) {
        // What was just ejected stays listed when its reader keeps it: it is opened again only when chosen.
        if (plugged_in != list.end()) {
            choose_drive(plugged_in->id);
        } else if (m_state == State::no_drive) {
            show_no_drive();
        }
        return;
    }
    if (!now && m_drives.service() == DriveService::missing &&
        (has_changes() || m_waits_for_service || m_ejects_once_open)) {
        if (!m_waits_for_service) {
            wait_for_service();
        }
        return;
    }
    const bool waited = std::exchange(m_waits_for_service, false);
    if (!now) {
        leave_drive(list, waited);
        return;
    }
    if (m_medium_in_doubt && m_state == State::opening && m_mounting.contains(m_drive.id)) {
        // Opening it anew can hide its files for a moment: the answer to it decides (medium_settled).
        return;
    }
    if (now->volume_id != m_drive.volume_id || (!waited && may_hold_another_medium(m_drive, *now))) {
        follow_medium(*now);
        return;
    }
    if (closes_instead(now)) {
        return;
    }
    if (waited) {
        // A doubt from before UDisks went away stays.
        m_medium_in_doubt = m_medium_in_doubt || may_hold_another_medium(m_drive, *now);
        m_drive = *now;
        if (m_drive.state == DriveState::locked) {
            choose_drive(m_drive.id);
        } else {
            // Read again, and the marks carried over to what is on it.
            open_drive();
        }
        return;
    }
    const bool ejected_elsewhere = m_state == State::ready && now->mount_point.isEmpty();
    // Remounted to another folder in one change: the window follows the new place, so no path of the old one is used.
    const bool remounted_elsewhere = m_state == State::ready && !now->mount_point.isEmpty() &&
                                     now->mount_point != m_mount_point;
    const bool state_changed = now->state != m_drive.state || now->reason != m_drive.reason;
    m_drive = *now;
    if (ejected_elsewhere) {
        show_ejected_elsewhere();
    } else if (state_changed) {
        choose_drive(m_drive.id);
    } else if (remounted_elsewhere) {
        // The preview's path is under the old folder.
        m_preview->stop();
        m_mount_point = now->mount_point;
        read_drive_again();
    } else {
        update_space();
        update_actions();
    }
}

void MainWindow::leave_drive(const QList<Drive>& list, bool waited) {
    if (closes_instead({})) {
        return;
    }
    const bool lost = has_changes();
    const QString name = drive_name(m_drive);
    const auto next = std::ranges::find_if(list, opens_itself);
    if (next == list.end()) {
        show_no_drive();
    } else {
        choose_drive(next->id);
    }
    if (lost) {
        const QString text =
            waited ? tr("The part of the system that looks after sticks and cards (UDisks) was started anew, and "
                        "Tidystick could not make sure that %1 is still the same one. What was marked for it was not "
                        "written and is not marked any more.")
                         .arg(name)
                   : taken_out_text(name);
        tell(NoticeKind::information, text);
    }
}

void MainWindow::show_ejected_elsewhere() {
    m_tag_reader.drop();
    m_background.drop();
    show_unusable(drive_icon(m_drive), tr("Ejected by another program"), ejected_elsewhere_text());
}

bool MainWindow::closes_instead(const std::optional<Drive>& now) {
    if (!m_ejects_once_open) {
        return false;
    }
    if (!now || now->volume_id != m_drive.volume_id) {
        // The drive that was written is gone: nothing is left to eject.
        m_ejects_once_open = false;
        close();
        return true;
    }
    if (now->state == DriveState::locked) {
        // It will not be opened, but it can be ejected.
        m_ejects_once_open = false;
        m_drive = *now;
        m_close_after_work = true;
        eject();
        return true;
    }
    return false;
}

void MainWindow::follow_medium(const Drive& now) {
    if (closes_instead(now)) {
        return;
    }
    if (now.volume_id != m_drive.volume_id) {
        const bool lost = has_changes();
        const QString name = drive_name(m_drive);
        // Nothing of the one before is said of this one.
        m_model.set_arrangement({});
        m_notice_after_opening.clear();
        forget_writes();
        choose_drive(now.id);
        if (lost) {
            tell(NoticeKind::information, taken_out_text(name));
        }
        return;
    }
    if (now.state == DriveState::locked) {
        choose_drive(now.id);
        return;
    }
    // Most often the same one, counted anew by its reader.
    if (m_state == State::unusable && (now.state != m_drive.state || now.reason != m_drive.reason)) {
        // What its page says is so no more: a card put back with its lock switch open, say.
        choose_drive(now.id);
        return;
    }
    m_drive = now;
    m_medium_in_doubt = true;
    if (m_state == State::unusable) {
        // Not opened by itself: it may have been ejected to be taken out.
        update_actions();
    } else if (m_state == State::ready && now.mount_point.isEmpty() && !now.old_mount) {
        show_ejected_elsewhere();
    } else {
        open_drive();
    }
}

bool MainWindow::medium_settled() {
    const auto now = find_drive(m_drive.id);
    if (!m_medium_in_doubt || !now) {
        return true;
    }
    if (now->volume_id != m_drive.volume_id || now->state == DriveState::locked) {
        follow_medium(*now);
        return false;
    }
    m_drive = *now;
    return true;
}

QString MainWindow::taken_out_text(const QString& name) {
    return tr("%1 was taken out before everything marked for it was written.").arg(name);
}

// What the page says follows from what the window did: a finished write is on the drive, marks were not.
QString MainWindow::ejected_elsewhere_text() const {
    const QString name = drive_name(m_drive);
    if (!m_write_failure.isEmpty()) {
        const QString text = tr("%1 is ejected. Take it out, or press “Read again” to go on with it.").arg(name) +
                             paragraph_break + m_write_failure;
        return !has_changes() || text.contains(marks_not_written_text())
                   ? text
                   : text + paragraph_break + marks_not_written_text();
    }
    if (m_changed_drive) {
        const QString text = tr("%1 is ejected. What was written to it is on it. Take it out, or press “Read again” to go on "
                                "with it.").arg(name);
        // Marks made after the write are not on it.
        return has_changes() ? text + paragraph_break + marks_not_written_text() : text;
    }
    if (has_changes()) {
        return tr("%1 is ejected. The marked changes were not written to it. Take it out, or press “Read again” "
                  "to go on with it.").arg(name);
    }
    return tr("It was not written to. Take it out, or press “Read again” to go on with it.");
}

void MainWindow::show_no_drive() {
    m_tag_reader.drop();
    m_background.drop();
    m_drive = {};
    m_medium_in_doubt = false;
    m_ejects_once_open = false;
    m_mount_point.clear();
    m_notice_after_opening.clear();
    forget_writes();
    m_drive_box->setCurrentIndex(-1);
    m_model.set_arrangement({});
    set_state(State::no_drive);
    if (m_drives.service() == DriveService::missing) {
        show_message(warning_icon(), tr("Sticks and cards cannot be found"),
                     tr("The part of the system that looks after them (UDisks) does not run. Ask the person who looks "
                        "after the computer to install or start “udisks2”."));
    } else {
        QString text = tr("Its files then show here, in the order a player plays them.");
        QStringList hidden;
        const QList<Drive> all = m_drives.list();
        for (const Drive& drive : all) {
            if (drive.kind == DriveKind::disk && !m_shows_disks) {
                hidden.append(drive_name(drive));
            }
        }
        if (!hidden.isEmpty()) {
            text += paragraph_break +
                    tr("Not shown, as it may be an external hard disk: %1. To see it, switch on “Show external hard disks” "
                       "in the File menu.").arg(names_text(hidden));
        } else if (!listed_drives().isEmpty()) {
            text += paragraph_break + tr("An external hard disk is opened only when you choose it above.");
        }
        show_message(drive_icon({}), tr("Plug in a USB stick or an SD card"), text);
    }
}

void MainWindow::wait_for_service() {
    m_tag_reader.drop();
    m_background.drop();
    show_unusable(warning_icon(), tr("Waiting for %1").arg(drive_name(m_drive)),
                  has_changes()
                      ? tr("The part of the system that looks after sticks and cards (UDisks) stopped, as it does for a moment "
                           "when the system is updated. Leave the stick or card plugged in: your marks are kept, and the list "
                           "comes back by itself. If it does not, ask the person who looks after the computer to start "
                           "“udisks2”.")
                      : tr("The part of the system that looks after sticks and cards (UDisks) stopped, as it does for a moment "
                           "when the system is updated. Leave the stick or card plugged in: the list comes back by itself. "
                           "If it does not, ask the person who looks after the computer to start “udisks2”."));
    m_waits_for_service = true;
}

void MainWindow::wait_after_write() {
    const auto kind = m_not_converted.isEmpty() ? NoticeKind::information : NoticeKind::warning;
    const QString left_out = m_not_converted.isEmpty() ? QString() : paragraph_break + not_converted_text();
    // The page takes the first one; the second waits for the list.
    notice_after_opening(kind, tr("%1 is written, in the order of your list.").arg(drive_name(m_drive)) + left_out);
    wait_for_service();
    tell_written_after_opening();
}

void MainWindow::tell_written_after_opening() {
    const auto kind = m_not_converted.isEmpty() ? NoticeKind::information : NoticeKind::warning;
    const QString left_out = m_not_converted.isEmpty() ? QString() : paragraph_break + not_converted_text();
    notice_after_opening(kind, tr("%1 is written, in the order of your list. Eject it when you are ready.")
                                       .arg(drive_name(m_drive)) + left_out);
}

std::vector<std::shared_future<void>> MainWindow::end_readings() {
    m_tag_reader.drop();
    m_preview->stop();
    // Those of a details window that is open end by themselves; a closed one has dropped its own.
    return {m_tag_reader.ended(), m_preview->files_closed(), m_info_readers.contents.ended(), m_info_readers.cluster.ended()};
}

void MainWindow::after_readings(std::function<void()> then) {
    const std::vector<std::shared_future<void>> readings = end_readings();
    m_background.drop();
    const auto has_ended = [](const std::shared_future<void>& reading) {
        return reading.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    };
    if (m_background.has_ended() && std::ranges::all_of(readings, has_ended)) {
        then();
        return;
    }
    m_background.start([then = std::move(then), readings](const std::stop_token&, const Background::Post& post) {
        std::ranges::for_each(readings, &std::shared_future<void>::wait);
        post(then);
    });
}

void MainWindow::choose_drive(const QString& id) {
    const auto drive = find_drive(id);
    if (!drive) {
        return;
    }
    m_tag_reader.drop();
    m_background.drop();
    const bool another = id != m_drive.id;
    if (another) {
        m_notice_after_opening.clear();
    }
    m_drive = *drive;
    m_medium_in_doubt = false;
    m_ejects_once_open = false;
    m_mount_point = drive->mount_point;
    m_wrote = false;
    m_drive_box->setCurrentIndex(m_drive_box->findData(id));
    hide_notice();
    m_has_boot_files = false;
    // The list goes with the drive opened anew. Marks of the drive left are not this one's, so its locked page must
    // not say they were not written; this drive's own marks are left for its locked page to say so.
    if (another || drive->state != DriveState::locked) {
        // This drive's own marks dropped by a change of its state are told, as the locked page tells them.
        if (!another && has_changes()) {
            notice_after_opening(NoticeKind::information, marks_not_written_text());
        }
        m_model.set_arrangement({});
    }
    if (another) {
        forget_writes();
    }
    if (drive->state == DriveState::locked) {
        show_locked(locked_text(*drive));
        return;
    }
    open_drive();
}

void MainWindow::open_drive() {
    m_has_boot_files = false;
    set_state(State::opening);
    show_message(drive_icon(m_drive), tr("Opening %1…").arg(drive_name(m_drive)), {});
    // Also one that is mounted already: only then is it known whether it can be written. One call is enough when the
    // user goes to another drive and comes back.
    after_readings([this, id = m_drive.id] {
        if (!m_mounting.contains(id)) {
            m_mounting.insert(id);
            m_cut_off_openings.remove(id);
            m_drives.mount(id);
        }
    });
}

void MainWindow::drive_mounted(const QString& id, const QString& mount_point) {
    m_mounting.remove(id);
    m_cut_off_openings.remove(id);
    if (id != m_drive.id || m_state != State::opening || !medium_settled()) {
        return;
    }
    if (std::exchange(m_ejects_once_open, false)) {
        m_close_after_work = true;
        eject();
        return;
    }
    m_mount_point = mount_point;
    m_background.start([this, root = path_of(mount_point)](const std::stop_token& stop, const Background::Post& post) {
        post([this, contents = read_drive(root, stop)]() mutable {
            if (contents && std::exchange(m_medium_in_doubt, false) && has_changes() &&
                *contents != m_model.arrangement().seen()) {
                const QString before = m_notice_after_opening.isEmpty() ? QString() : m_notice_after_opening + paragraph_break;
                notice_after_opening(NoticeKind::warning, before + marks_not_written_text());
                m_model.set_arrangement({});
            }
            use_contents(std::move(contents), has_changes());
        });
    });
}

void MainWindow::drive_mount_failed(const QString& id, DriveError error) {
    m_mounting.remove(id);
    const bool cut_off = m_cut_off_openings.remove(id) && error == DriveError::no_service;
    if (id != m_drive.id || m_state != State::opening || !medium_settled()) {
        return;
    }
    if (std::exchange(m_ejects_once_open, false)) {
        m_close_after_work = true;
        eject();
        return;
    }
    if (cut_off) {
        // The restart ended that call: UDisks is back.
        open_drive();
        return;
    }
    show_unusable(warning_icon(),
                  tr("%1 could not be opened").arg(drive_name(m_drive)), mount_error_text(error));
    m_offers_prepare = error == DriveError::damaged;
    update_actions();
}

void MainWindow::read_drive_again() {
    if (m_state != State::ready) {
        if (m_drive.state == DriveState::locked) {
            choose_drive(m_drive.id);
        } else {
            open_drive();
        }
        return;
    }
    // A name that is being typed counts when the drive can hold it; the list is replaced by the reading.
    static_cast<void>(m_view->finish_editing());
    // The preview plays on while the drive is read; a reading that differs stops it (use_contents).
    m_background.start([this, root = path_of(m_mount_point)](const std::stop_token& stop, const Background::Post& post) {
        post([this, contents = read_drive(root, stop)]() mutable {
            if (m_state == State::ready && (!contents || *contents != m_model.arrangement().seen())) {
                use_contents(std::move(contents), has_changes());
            }
            emit drive_read_again();
        });
    });
}

void MainWindow::use_contents(std::expected<DriveContents, Error> contents, bool keep_changes) {
    // A new reading of the drive stops the preview.
    m_preview->stop();
    if (!contents) {
        m_tag_reader.drop();
        if (contents.error().kind == ErrorKind::starts_computer) {
            m_has_boot_files = true;
            show_locked(message(contents.error()));
            return;
        }
        const QString why = message(contents.error());
        show_unusable(warning_icon(), left_title(),
                      m_write_failure.isEmpty() || why == m_write_failure ? why
                                                                          : m_write_failure + paragraph_break + why);
        offer_prepare_if_damaged(contents.error());
        return;
    }
    const QStringList open = m_view->open_folders();
    bool carried_over = true;
    QStringList dropped;
    m_model.set_arrangement(keep_changes ? m_model.arrangement().rebased(*contents, &carried_over, &dropped)
                                         : Arrangement(std::move(*contents)));
    m_view->open_folders(open);
    // One notice with a fresh reading: the notice of what came of opening the drive (a failed eject, rename or
    // prepare) first, then the warnings about the drive.
    QList<NoticePart> parts;
    if (!m_notice_after_opening.isEmpty()) {
        parts.append({.about = NoticeAbout::other,
                      .kind = m_kind_after_opening,
                      .text = std::exchange(m_notice_after_opening, {})});
    }
    if (!keep_changes) {
        if (auto warnings = drive_warnings()) {
            parts.append(*std::move(warnings));
        }
    }
    if (!carried_over) {
        // Why a write ended stays beside it, but for the outcomes that tell of kept marks (use_write_result).
        m_notice_parts.removeIf([](const NoticePart& part) {
            return part.text == changed_meanwhile_text() || part.text == stopped_text();
        });
        parts.append({.about = NoticeAbout::other,
                      .kind = NoticeKind::warning,
                      .text = tr("Another program changed what is on it, and your marks do not fit it any more, so they "
                                 "could not be kept. The list shows what is on it now: mark your changes again before you "
                                 "write.")});
    }
    if (keep_changes && carried_over && dropped.isEmpty() && !has_changes()) {
        // Everything wished for is on it.
        settle_write_failure();
    }
    if (!dropped.isEmpty()) {
        parts.append({.about = NoticeAbout::other,
                      .kind = NoticeKind::warning,
                      .text = tr("The folder these were to go into is no longer there, so they were taken out of the list: %1")
                                  .arg(names_text(dropped))});
    }
    parts.append(std::exchange(m_told_with_list, {}));
    if (!parts.isEmpty()) {
        show_notice_parts(parts, m_notice_appends);
    } else if (!keep_changes) {
        hide_notice();
    }
    set_state(State::ready);
    m_view->setFocus();
    read_tags();
}

// ---- Titles and track numbers ----

bool MainWindow::has_titles_to_ask() const {
    const Arrangement& arrangement = m_model.arrangement();
    return std::ranges::any_of(arrangement.shown_entries(), [this, &arrangement](int entry) {
        return arrangement.is_audio(entry) && !arrangement.tags(entry) &&
               (m_tags_asked_list != m_model.list_number() || !m_tags_asked.contains(entry));
    });
}

void MainWindow::read_tags() {
    std::vector<std::pair<int, fs::path>> files;
    const Arrangement& arrangement = m_model.arrangement();
    if (m_tags_asked_list != m_model.list_number()) {
        m_tags_asked.clear();
        m_tags_asked_list = m_model.list_number();
    }
    for (const int entry : arrangement.shown_entries()) {
        if (arrangement.is_audio(entry) && !arrangement.tags(entry)) {
            files.emplace_back(entry, arrangement.readable_path(entry, path_of(m_mount_point)));
            m_tags_asked.insert(entry);
        }
    }
    if (files.empty() && m_tags_read) {
        return;
    }
    m_tags_read = false;
    update_actions();
    const auto use = [this](const TagBatch& batch) {
        for (const auto& [entry, tags] : batch) {
            m_model.set_tags(entry, tags);
        }
        // A converted song's size is estimated by its length.
        update_space();
    };
    m_tag_reader.start([this, use, files = std::move(files)](const std::stop_token& stop, const Background::Post& post) {
        TagBatch batch;
        for (const auto& [entry, path] : files) {
            if (stop.stop_requested()) {
                return;
            }
            // One that is not there (an interrupted run left it elsewhere) is asked again after the next reading.
            std::error_code error;
            if (fs::exists(path, error)) {
                batch.emplace_back(entry, read_audio_tags(path).value_or(AudioTags{}));
            }
            if (batch.size() == tags_a_batch) {
                post([use, full = std::exchange(batch, {})] { use(full); });
            }
        }
        post([this, use, batch] {
            use(batch);
            m_tags_read = true;
            update_actions();
        });
    });
}

// ---- Adding and sorting ----

void MainWindow::collect_files(const std::vector<fs::path>& paths, int folder, int row, QStringList notices) {
    const fs::path drive = path_of(m_mount_point);
    // A path that reaches the drive through a link is on it as well, not outside it: compare the devices.
    const dev_t drive_device = m_model.arrangement().seen().device;
    std::vector<fs::path> outside;
    bool some_on_drive = false;
    bool some_around_drive = false;
    for (const fs::path& given : paths) {
        const fs::path path = without_end_slash(given);
        const auto [end, rest] = std::ranges::mismatch(drive, path);
        struct stat status {};
        const bool on_device = ::stat(path.c_str(), &status) == 0 && status.st_dev == drive_device;
        if (end == drive.end() || on_device) {
            some_on_drive = true;
        } else if (rest == path.end()) {
            some_around_drive = true;
        } else {
            outside.push_back(path);
        }
    }
    // Every reason that holds is told, one under the other.
    if (some_around_drive) {
        notices.append(tr("A folder that this stick or card is in cannot be copied to it. Choose what is in that "
                          "folder."));
    }
    if (some_on_drive) {
        notices.append(on_drive_already_text());
    }
    if (!notices.isEmpty()) {
        show_notice(NoticeKind::information, notices.join(paragraph_break), NoticeAbout::adding);
    }
    if (outside.empty()) {
        return;
    }
    set_state(State::collecting);
    m_background.start([this, outside, drive_device, folder, row, notices](const std::stop_token& stop, const Background::Post& post) {
        post([this, stop, folder, row, notices, incoming = collect(outside, stop, drive_device)] {
            // Asked before the drives: a reading they start drops this job, which is no stop by the user.
            const bool stopped = stop.stop_requested();
            set_state(State::ready);
            const Drive drive = m_drive;
            const quint64 list = m_model.list_number();
            const bool marked_before = has_changes();
            // For a drive mounted elsewhere meanwhile this starts a reading, which carries over what is added now.
            update_drives();
            if (stopped) {
                return;
            }
            if (m_state == State::ready && m_model.list_number() == list) {
                use_incoming(incoming, folder, row, notices);
            } else if (m_drive.id == drive.id && m_drive.volume_id == drive.volume_id) {
                tell_not_added(notices);
            } else if (!marked_before) {
                // The files looked at were to be marked; with marks made before, update_drives has said it.
                tell(NoticeKind::information, m_drives.service() == DriveService::missing
                                                  ? not_added_text()
                                                  : taken_out_text(drive_name(drive)));
            }
        });
    });
}

QString MainWindow::on_drive_already_text() {
    return tr("Some of these are on this stick or card already. Drag them inside the list.");
}

QString MainWindow::not_added_text() {
    return tr("The files were not added to the list.");
}

QString MainWindow::nothing_added_text() {
    return tr("The list was read again meanwhile, so nothing was added. Add the files again.");
}

void MainWindow::tell_with_list(const QStringList& texts, NoticeAbout about) {
    QList<NoticePart> parts;
    for (const QString& text : texts) {
        parts.append({.about = about, .kind = NoticeKind::information, .text = text});
    }
    if (m_state == State::ready) {
        // Beside what the reading that changed the list has to tell.
        show_notice_parts(parts, true);
    } else {
        m_told_with_list = parts;
    }
}

void MainWindow::tell_not_added(const QStringList& notices) {
    if (m_state == State::unusable) {
        m_message_text->setText(m_message_text->text() + paragraph_break + not_added_text());
    }
    tell_with_list(notices + QStringList{nothing_added_text()}, NoticeAbout::adding);
}

void MainWindow::use_incoming(const Incoming& incoming, int folder, int row, QStringList notices) {
    auto policy = DuplicatePolicy::leave_out;
    const int duplicates = m_model.arrangement().count_duplicates(incoming, folder);
    const quint64 list = m_model.list_number();
    const QString drive = m_drive.id;
    if (duplicates > 0) {
        QMessageBox question(QMessageBox::Question, windowTitle(),
                             tr("%n of these are in the list already, by their names.", nullptr, duplicates),
                             QMessageBox::Cancel, this);
        QPushButton* leave_out = question.addButton(tr("Leave those out"), QMessageBox::AcceptRole);
        const QPushButton* keep_both = question.addButton(tr("Add them as well"), QMessageBox::ActionRole);
        question.setDefaultButton(leave_out);
        question.exec();
        if (question.clickedButton() == keep_both) {
            policy = DuplicatePolicy::keep_both;
        } else if (question.clickedButton() != leave_out) {
            return;
        }
    }
    if (m_drive.id != drive) {
        return;
    }
    if (m_state != State::ready || m_model.list_number() != list) {
        tell_not_added(notices);
        return;
    }
    m_model.add(incoming, folder, row, policy);
    // Said already where some of what was dropped itself is on the drive.
    if (incoming.some_on_drive && !notices.contains(on_drive_already_text())) {
        notices.append(on_drive_already_text());
    }
    if (!incoming.left_out.isEmpty()) {
        notices.append(tr("Not in the list, as they could not be read: %1").arg(names_text(incoming.left_out)));
    }
    if (!incoming.linked_folders.isEmpty()) {
        notices.append(tr("Not in the list, as they are links to a folder: %1").arg(names_text(incoming.linked_folders)));
    }
    if (notices.isEmpty()) {
        // An earlier notice of this action no longer holds.
        renew_notice(NoticeAbout::adding);
    } else {
        show_notice(NoticeKind::information, notices.join(paragraph_break), NoticeAbout::adding);
    }
    read_tags();
}

std::pair<int, int> MainWindow::place_to_add() const {
    const std::vector<int> chosen = m_view->chosen_entries();
    if (chosen.empty()) {
        return {top_entry, -1};
    }
    // Nothing comes to a place that is to be deleted.
    if (m_model.arrangement().is_deleted(chosen.back())) {
        return {top_entry, -1};
    }
    const PlannedEntry& last = m_model.arrangement().entry(chosen.back());
    // Nothing comes to the trash, nor to a folder another drive is mounted on.
    if (last.folder && !m_model.arrangement().is_trash(chosen.back()) && !m_model.arrangement().is_other_drive(chosen.back())) {
        return {chosen.back(), -1};
    }
    return {last.parent, m_model.index_of(chosen.back()).row() + 1};
}

void MainWindow::add_files() {
    const QString drive = m_drive.id;
    const quint64 list = m_model.list_number();
    add_chosen(QFileDialog::getOpenFileNames(this, tr("Add files")), drive, list);
}

void MainWindow::add_folder() {
    const QString drive = m_drive.id;
    const quint64 list = m_model.list_number();
    const QString name = QFileDialog::getExistingDirectory(this, tr("Add folder"));
    add_chosen(name.isEmpty() ? QStringList() : QStringList{name}, drive, list);
}

void MainWindow::add_chosen(const QStringList& names, const QString& drive, quint64 list) {
    // The stick may have been swapped for another while the question was open.
    if (names.isEmpty() || m_drive.id != drive) {
        return;
    }
    if (m_state != State::ready || m_model.list_number() != list) {
        tell_not_added({});
        return;
    }
    const auto [folder, row] = place_to_add();
    collect_files(paths_of(names), folder, row, {});
}

int MainWindow::folder_to_sort() const {
    const std::vector<int> chosen = m_state == State::ready ? m_view->chosen_entries() : std::vector<int>();
    const bool one_folder = chosen.size() == 1 && m_model.arrangement().entry(chosen.front()).folder &&
                            !m_model.arrangement().is_trash(chosen.front()) &&
                            !m_model.arrangement().is_deleted(chosen.front());
    return one_folder ? chosen.front() : top_entry;
}

void MainWindow::sort(SortKey key) {
    m_model.sort_entries(folder_to_sort(), key);
}

void MainWindow::number_names(Numbering how) {
    if (m_state != State::ready || !m_view->finish_editing()) {
        return;
    }
    const Arrangement::Numbered numbered = m_model.number_entries(folder_to_sort(), how);
    if (numbered.refused.empty()) {
        if (numbered.change.empty()) {
            show_notice(NoticeKind::information,
                        how == Numbering::add ? tr("Nothing to number: the names have their numbers already, or there are "
                                                   "none here.")
                                              : tr("No numbers put here by Tidystick are left to take off."),
                        NoticeAbout::numbering);
        } else {
            // An earlier notice of this action no longer holds.
            renew_notice(NoticeAbout::numbering);
        }
        return;
    }
    QStringList names;
    for (const auto& refused : numbered.refused) {
        names.append(refused.first);
    }
    show_notice(NoticeKind::information,
                tr("Left as they are, as their new names could not be used here (too long, the same as another, not "
                   "allowed, or one that starts a computer): %1")
                    .arg(names_text(names)),
                NoticeAbout::numbering);
}

void MainWindow::rename_chosen() {
    const std::vector<int> chosen = m_view->chosen_entries();
    if (m_state == State::ready && chosen.size() == 1 && m_rename_action->isEnabled()) {
        m_view->rename(chosen.front());
    }
}

void MainWindow::convert(AudioFormat target) {
    if (m_state != State::ready || !m_view->finish_editing() || !can_convert()) {
        return;
    }
    const Arrangement::Converted converted = m_model.convert(m_view->chosen_entries(), target);
    QStringList left_out;
    if (converted.same_format > 0) {
        left_out.append(tr("%n audio file(s) in %1 already", nullptr, converted.same_format).arg(audio_format_name(target)));
    }
    if (converted.not_audio > 0) {
        left_out.append(tr("%n file(s) that are not audio", nullptr, converted.not_audio));
    }
    if (!converted.refused.isEmpty()) {
        left_out.append(tr("%1, as the new name could not be used here (the same as another, too long or not allowed)")
                            .arg(names_text(converted.refused)));
    }
    if (left_out.isEmpty()) {
        // An earlier notice of this action no longer holds.
        renew_notice(NoticeAbout::converting);
        return;
    }
    show_notice(NoticeKind::information, tr("Not converted: %1.").arg(left_out.join(tr("; "))),
                NoticeAbout::converting);
}

void MainWindow::edit_conversion_settings() {
    ConversionDialog dialog(read_conversion_settings(), this);
    if (dialog.exec() == QDialog::Accepted) {
        save_conversion_settings(dialog.settings());
        m_model.set_conversion_settings(dialog.settings());
        // The converted files' sizes are estimated by the settings.
        update_space();
    }
}

QStringList MainWindow::conversions_text() const {
    const Arrangement& arrangement = m_model.arrangement();
    QStringList texts;
    for (const auto& [target, count] : arrangement.conversions()) {
        texts.append(tr("%n audio file(s) will be converted to %1.", nullptr, count).arg(audio_format_name(target)));
    }
    if (arrangement.has_lossy_conversions()) {
        texts.append(tr("Some go from one lossy format to another: they lose a little more of their sound."));
    }
    if (const auto replaced = static_cast<int>(arrangement.replaced_by_conversions().size()); replaced > 0) {
        texts.append(tr("%n audio file(s) on the stick or card will be replaced by the converted copy and deleted; "
                        "this may be the only copy.",
                        nullptr, replaced));
    }
    return texts;
}

// ---- Writing and ejecting ----

void MainWindow::write() {
    if (m_state != State::ready || !m_view->finish_editing()) {
        return;
    }
    QStringList texts = warnings(m_drive, m_model.arrangement());
    const bool replaces = !m_model.arrangement().replaced_by_conversions().empty();
    const bool deletes = m_model.arrangement().has_deletions() || replaces;
    if (m_model.arrangement().has_deletions()) {
        texts.append(deletions_text());
    }
    texts.append(conversions_text());
    if (!texts.isEmpty()) {
        QMessageBox question(QMessageBox::Warning, windowTitle(), texts.join(u'\n'), QMessageBox::Cancel, this);
        question.setInformativeText(deletes ? tr("A deleted file cannot be brought back. Write it anyway?")
                                            : tr("Write to it anyway?"));
        if (deletes) {
            question.setDetailedText(deletions_list().join(u'\n'));
        }
        const QPushButton* write = question.addButton(deletes ? tr("Delete and write") : tr("Write"),
                                                      QMessageBox::AcceptRole);
        question.setDefaultButton(QMessageBox::Cancel);
        const QString drive = m_drive.id;
        const quint64 list = m_model.list_number();
        question.exec();
        if (question.clickedButton() != write || m_drive.id != drive) {
            return;
        }
        if (m_state != State::ready || m_model.list_number() != list) {
            tell_with_list({tr("The list was read again meanwhile, so nothing was written. Look it over before you press "
                               "“Write” again.")},
                           NoticeAbout::other);
            return;
        }
    }
    hide_notice();
    m_write_began = false;
    // Stays so when the drive goes and the write's end is never looked at.
    m_after_write = AfterWrite::close;
    set_state(State::writing);
    m_background.start([this, readings = end_readings(), root = path_of(m_mount_point), seen = m_model.arrangement().seen(),
                        plan = m_model.arrangement().write_plan(read_conversion_settings())](const std::stop_token& stop, const Background::Post& post) {
        // Nothing else reads the drive while it is written.
        std::ranges::for_each(readings, &std::shared_future<void>::wait);
        auto last_report = std::chrono::steady_clock::time_point();
        auto last_phase = WritePhase::checking;
        const auto report = [&](const WriteProgress& progress) {
            const auto now = std::chrono::steady_clock::now();
            if (progress.phase == last_phase && now - last_report < progress_interval) {
                return;
            }
            last_report = now;
            last_phase = progress.phase;
            post([this, progress] { use_progress(progress); });
        };
        post([this, result = write_drive(root, seen, plan, report, stop)] { use_write_result(result); });
    });
}

QString MainWindow::text_of(const WriteProgress& progress) {
    const QString name = QFile::decodeName(progress.name.c_str());
    switch (progress.phase) {
    case WritePhase::checking:
        return tr("Looking at the stick or card…");
    case WritePhase::converting:
        return tr("Converting %1 on this computer…").arg(name);
    case WritePhase::moving:
        return tr("Putting files and folders in place. Do not unplug it yet…");
    case WritePhase::deleting:
        return tr("Deleting %1. Do not unplug it yet…").arg(name);
    case WritePhase::copying:
        return tr("Copying %1. Do not unplug it yet…").arg(name);
    case WritePhase::ordering:
        return tr("Setting the order. Do not unplug it yet…");
    case WritePhase::finishing:
        return tr("Finishing. Do not unplug it yet…");
    }
    return {};
}

void MainWindow::use_progress(const WriteProgress& progress) {
    if (m_state != State::writing) {
        return;
    }
    m_progress_text->setText(text_of(progress));
    if (progress.phase != WritePhase::checking && progress.phase != WritePhase::converting) {
        m_write_began = true;
    }
    switch (progress.phase) {
    case WritePhase::checking:
        return;
    case WritePhase::converting:
    case WritePhase::copying:
        m_progress->setRange(0, bar_steps);
        m_progress->setValue(steps_of(progress.bytes_done, progress.bytes_total));
        return;
    case WritePhase::finishing:
        m_stop->setEnabled(false);
        break;
    case WritePhase::moving:
    case WritePhase::deleting:
    case WritePhase::ordering:
        break;
    }
    m_progress->setRange(0, 0);
}

QString MainWindow::changed_meanwhile_text() {
    return tr("Another program changed what is on it, so writing stopped. The list is up to date again and "
              "your marks were kept. Look it over, then press “Write” again.");
}

QString MainWindow::stopped_text() {
    return tr("Stopped. What was written so far is on it; the rest is still marked. “Write” goes on.");
}

void MainWindow::use_write_result(const std::expected<WriteCounts, Error>& result) {
    m_notice_appends = true;
    m_not_converted.clear();
    m_changed_drive = m_changed_drive || m_write_began;
    if (result) {
        m_wrote = true;
        m_changed_drive = true;
        m_drive_failed = false;
        m_write_failure.clear();
        for (const std::string& name : result->not_converted) {
            m_not_converted.append(QFile::decodeName(name.c_str()));
        }
        // Re-read the drive so the model no longer shows unwritten marks: Eject must not ask about them,
        // and a second Write must not fail against the stale seen state.
        read_back_after_write(std::nullopt);
        return;
    }
    const Error& error = result.error();
    // A drive the kernel made read-only after an error on it is not one with a lock switch: whether the device
    // takes no writes at all (Drive::write_protected, as the drives list it now) tells the two apart.
    const auto listed = find_drive(m_drive.id);
    const Error told = error.kind == ErrorKind::locked && listed && !listed->write_protected
                           ? Error{ErrorKind::made_read_only, error.name}
                           : error;
    if (m_write_began) {
        // What an earlier write put on it may be changed by now.
        m_wrote = false;
        m_drive_failed = is_fault_of_drive(told.kind);
        // Stopped by the user, there is no fault to tell and nothing to try again.
        m_write_failure = error.kind == ErrorKind::cancelled ? tr("Not everything that was marked is written.") : message(told);
    }
    if (error.kind == ErrorKind::cancelled) {
        show_notice(NoticeKind::information, stopped_text());
    } else if (!listed && m_drives.service() == DriveService::ready) {
        // A stick pulled out answers as a fault or as a change; told as gone when it is no longer listed.
        show_notice(NoticeKind::warning, message({ErrorKind::drive_gone}));
    } else if (error.kind == ErrorKind::changed) {
        show_notice(NoticeKind::warning, changed_meanwhile_text());
    } else {
        show_notice(NoticeKind::warning, message(told));
    }
    // Still at work until the list is as the drive is, so nothing else starts or is asked meanwhile.
    read_back_after_write(told);
}

// One read-back for both ways a write ends, which had drifted apart. A failed read-back first gives the write's
// outcome, then why the drive could not be read; a read-back that works refreshes the list either way.
void MainWindow::read_back_after_write(const std::optional<Error>& write_error) {
    set_state(State::writing);
    m_stop->setEnabled(false);
    m_background.start([this, root = path_of(m_mount_point), write_error](const std::stop_token&, const Background::Post& post) {
        post([this, write_error, contents = read_drive(root)]() mutable {
            const QString id = m_drive.id;
            const QString name = drive_name(m_drive);
            const bool read_back = contents.has_value();
            if (!read_back) {
                read_back_failed(write_error, contents.error());
            } else if (write_error) {
                set_state(State::ready);
                m_drives.refresh();
                if (find_drive(m_drive.id)) {
                    use_contents(std::move(contents), true);
                }
            } else {
                // The write is on the drive, so its marks are not unwritten any more: clear them before the list
                // is refreshed, that a drive taken out in between is not reported as holding unwritten marks.
                const QStringList open = m_view->open_folders();
                m_model.set_arrangement({});
                set_state(State::ready);
                // refresh() reads asynchronously, so the state stays ready here; the list may have lost the drive.
                m_drives.refresh();
                const bool there = find_drive(id).has_value();
                if (there) {
                    use_contents(std::move(contents), false);
                    m_view->open_folders(open);
                }
                // The notice is only for a drive that is still there and was read back; another page may be shown now.
                if (there && m_drive.id == id) {
                    show_notice(NoticeKind::information,
                                tr("%1 is written, in the order of your list. Eject it when you are ready.").arg(name));
                    if (!m_not_converted.isEmpty()) {
                        show_notice(NoticeKind::warning, not_converted_text());
                    }
                }
            }
            m_notice_appends = false;
            if (!write_error && m_drives.service() == DriveService::missing && m_drive.id == id && !find_drive(id)) {
                wait_after_write();
            }
            update_drives();
            if (m_medium_in_doubt && m_state == State::opening) {
                // It is opened anew, as its medium was counted anew meanwhile: what came of the write is told then.
                if (write_error) {
                    notice_after_opening(NoticeKind::warning, m_notice_text->text());
                } else {
                    tell_written_after_opening();
                }
            }
            after_write(write_error.has_value(), read_back, id);
        });
    });
}

void MainWindow::after_write(bool failed, bool read_back, const QString& id) {
    const bool left_out = !failed && !m_not_converted.isEmpty();
    // The page of the drive says what was left out; with the drive gone, a message does.
    const bool shown = m_drive.id == id;
    if (left_out && !shown) {
        tell(NoticeKind::warning, not_converted_text());
    }
    const bool there = find_drive(id).has_value() && m_drive.id == id;
    m_after_write = failed || ((left_out || !read_back) && shown) ? AfterWrite::stay_open
                    : there                       ? AfterWrite::eject
                                                  : AfterWrite::close;
    if (m_close_after_work) {
        if (m_after_write == AfterWrite::stay_open) {
            m_close_after_work = false;
        } else if (m_after_write == AfterWrite::eject) {
            eject_and_close();
        } else {
            close();
        }
    }
}

QString MainWindow::not_converted_text() const {
    return tr("These could not be converted, so they were left out: %1").arg(names_text(m_not_converted));
}

void MainWindow::read_back_failed(const std::optional<Error>& write_error, const Error& read_error) {
    const QString name = drive_name(m_drive);
    const QString read_text = message(read_error);
    const QString write_text = write_error ? message(*write_error) : QString();
    // The write's outcome first, then why the drive could not be read: after a write that went through, the user
    // must still learn that the files are on it.
    QString outcome = write_error ? write_text : tr("%1 is written, in the order of your list.").arg(name);
    if (!write_error && !m_not_converted.isEmpty()) {
        outcome += paragraph_break + not_converted_text();
    }
    const QString text = outcome == read_text ? read_text : outcome + paragraph_break + read_text;
    // A written drive's marks are not unwritten: clear them, and stop a preview that holds the drive.
    if (!write_error) {
        m_model.set_arrangement({});
        m_preview->stop();
        m_tag_reader.drop();
    }
    if (read_error.kind == ErrorKind::starts_computer) {
        // The locked page clears the marks, so a close is not asked about them.
        m_has_boot_files = true;
        show_locked(text);
    } else {
        const QString title = write_error ? left_title() : tr("%1 could not be read again").arg(name);
        show_unusable(warning_icon(), title, text);
        offer_prepare_if_damaged(read_error);
    }
    m_drives.refresh();
}

QString MainWindow::deletions_text() const {
    const Arrangement& arrangement = m_model.arrangement();
    int files = 0;
    int folders = 0;
    for (const int root : arrangement.deletions()) {
        std::vector<int> waiting{root};
        while (!waiting.empty()) {
            const int next = waiting.back();
            waiting.pop_back();
            if (arrangement.entry(next).on_drive != no_entry) {
                ++(arrangement.entry(next).folder ? folders : files);
            }
            std::ranges::copy(arrangement.children(next), std::back_inserter(waiting));
        }
    }
    QStringList parts;
    if (files > 0) {
        parts.append(tr("%n file(s)", nullptr, files));
    }
    if (folders > 0) {
        parts.append(tr("%n folder(s)", nullptr, folders));
    }
    return tr("These will be deleted from the stick or card for good, without going to a trash: %1.")
        .arg(parts.join(tr(" and ")));
}

QStringList MainWindow::deletions_list() const {
    const Arrangement& arrangement = m_model.arrangement();
    QStringList lines;
    bool trash = false;
    for (const int root : arrangement.deletions()) {
        if (arrangement.is_trash(arrangement.entry(root).parent)) {
            trash = true;
            continue;
        }
        lines.append(arrangement.path_on_drive(root));
    }
    if (trash) {
        lines.append(tr("Everything in the trash"));
    }
    for (const int replaced : arrangement.replaced_by_conversions()) {
        lines.append(tr("%1 (replaced by its converted copy)").arg(arrangement.path_on_drive(replaced)));
    }
    return lines;
}

bool MainWindow::may_drop_changes(const QString& question) {
    // A name that is being typed counts when the drive can hold it; one it cannot is dropped with the rest.
    if (m_state == State::ready) {
        static_cast<void>(m_view->finish_editing());
    }
    // Files that are still looked at are to be marked as soon as that ends.
    if (!has_changes() && m_state != State::collecting) {
        return true;
    }
    QMessageBox box(QMessageBox::Question, windowTitle(), tr("The changes are only marked, not written yet."),
                    QMessageBox::Cancel, this);
    box.setInformativeText(question);
    const QPushButton* drop = box.addButton(tr("Do not write them"), QMessageBox::DestructiveRole);
    box.setDefaultButton(QMessageBox::Cancel);
    box.exec();
    return box.clickedButton() == drop;
}

void MainWindow::eject_after_changes() {
    const QString drive = m_drive.id;
    if ((m_state == State::ready || m_state == State::unusable) &&
        may_drop_changes(tr("Eject without writing them?")) && !is_working() && m_drive.id == drive &&
        find_drive(drive)) {
        // Unwritten marks were dropped: the list's order is not what is on the drive. Clearing them here keeps a
        // failed eject's warning from being replaced by "the marked changes were not written" on the re-open.
        if (has_changes()) {
            m_wrote = false;
            settle_write_failure();
            m_model.set_arrangement({});
        }
        eject();
    }
}

void MainWindow::eject() {
    // m_wrote is kept: drive_ejected and drive_eject_failed say whether what was written is on it.
    set_state(State::ejecting);
    after_readings([this, id = m_drive.id] { m_drives.eject(id); });
}

void MainWindow::eject_and_close() {
    if (m_state == State::opening) {
        // Two things at once on one drive are refused.
        m_close_after_work = false;
        m_ejects_once_open = true;
        return;
    }
    m_close_after_work = true;
    eject();
}

void MainWindow::drive_ejected(const QString& id) {
    if (id != m_drive.id || m_state != State::ejecting) {
        return;
    }
    hide_notice();
    const QString name = drive_name(m_drive);
    const QString outcome = m_wrote                     ? tr("%1 is written, in the order of your list.").arg(name)
                            : m_write_failure.isEmpty() ? tr("%1 is ejected.").arg(name)
                                                        : tr("%1 is ejected.").arg(name) + paragraph_break + m_write_failure;
    forget_writes();
    m_model.set_arrangement({});
    set_state(State::done);
    show_message(QIcon::fromTheme(QStringLiteral("dialog-ok"), style()->standardIcon(QStyle::SP_DialogApplyButton)),
                 tr("Safe to unplug"), outcome);
    update_drives();
    if (m_close_after_work) {
        close();
    }
}

void MainWindow::drive_eject_failed(const QString& id, DriveError error) {
    if (id != m_drive.id || m_state != State::ejecting) {
        return;
    }
    const bool close_after = std::exchange(m_close_after_work, false);
    const QString what = m_wrote                     ? tr("Everything is written.") + u' '
                         : m_write_failure.isEmpty() ? QString()
                                                     : m_write_failure + paragraph_break;
    const QString text = what + eject_error_text(error);
    if (!find_drive(id)) {
        // As after an eject: it stays shown until a drive is plugged in or chosen.
        forget_writes();
        m_model.set_arrangement({});
        set_state(State::done);
        show_message(warning_icon(), tr("Not ejected"), text);
        update_drives();
        // A drive that is gone needs no eject: a window closed during the work closes now.
        if (close_after) {
            close();
        }
        return;
    }
    // Read again: the list now shows what is on it. It may be closed by now, and is opened again then.
    notice_after_opening(NoticeKind::warning, text);
    // What was written is so for the next eject too.
    const bool wrote = m_wrote;
    choose_drive(id);
    m_wrote = wrote;
}

// ---- Preparing a drive for a player ----

bool MainWindow::can_prepare(const QList<Drive>& list) const {
    const bool possible = m_state == State::ready || (m_state == State::unusable && m_offers_prepare);
    return possible && !m_drive.write_protected && find_in(list, m_drive.id);
}

bool MainWindow::starts_computer() const {
    return m_has_boot_files || m_drive.reason == DriveReason::boot_image ||
           m_drive.reason == DriveReason::boot_partition;
}

void MainWindow::prepare() {
    const QString drive = m_drive.id;
    const QList<Drive> list = listed_drives();
    if (!can_prepare(list) || !may_drop_changes(tr("Prepare it without writing them?")) || m_drive.id != drive ||
        !can_prepare(listed_drives())) {
        return;
    }
    look([this](const std::optional<HeldFiles>& held) { ask_to_prepare(held, {}); });
}

void MainWindow::look(const std::function<void(const std::optional<HeldFiles>&)>& then) {
    const State before = m_state;
    set_state(State::looking);
    const auto drive = find_drive(m_drive.id);
    const QString place = drive ? drive->mount_point : QString();
    m_background.start([this, place, before, then](const std::stop_token& stop, const Background::Post& post) {
        const auto held = place.isEmpty() ? std::nullopt : look_at(path_of(place), stop);
        post([this, stop, held, before, then] {
            set_state(before);
            update_drives();
            if (!stop.stop_requested() && can_prepare(listed_drives())) {
                then(held);
            }
        });
    });
}

void MainWindow::ask_to_prepare(const std::optional<HeldFiles>& held, const std::optional<Preparation>& asked_before) {
    const Drive seen = m_drive;
    PrepareDialog dialog({.drive = seen,
                          .held = held,
                          .starts_computer = starts_computer() || (held && held->boot_files),
                          .changed_meanwhile = asked_before.has_value()},
                         this);
    if (asked_before) {
        dialog.fill_in(*asked_before);
    }
    reject_on_change(dialog, seen, [this] { return can_prepare(listed_drives()); });
    if (dialog.exec() != QDialog::Accepted || m_drive.id != seen.id || !can_prepare(listed_drives())) {
        return;
    }
    const Preparation preparation = dialog.preparation();
    look([this, seen, held, preparation](const std::optional<HeldFiles>& now) {
        if (now != held) {
            ask_to_prepare(now, preparation);
        } else {
            m_model.set_arrangement({});
            forget_writes();
            hide_notice();
            set_state(State::preparing);
            show_message(drive_icon(seen), tr("Preparing %1…").arg(drive_name(seen)), {});
            after_readings([this, seen, preparation] { m_drives.prepare(seen, preparation); });
        }
    });
}

void MainWindow::drive_prepared(const QString& id) {
    if (id != m_drive.id || m_state != State::preparing) {
        return;
    }
    notice_after_opening(NoticeKind::information,
                         tr("It is prepared for the player. Drag files and folders into the list."));
    choose_drive(id);
    update_drives();
    if (m_close_after_work) {
        close();
    }
}

void MainWindow::drive_prepare_failed(const QString& id, DriveError error) {
    if (id != m_drive.id || m_state != State::preparing) {
        return;
    }
    drive_work_failed(id, tr("Not prepared"), prepare_error_text(error));
}

// What preparing and renaming share: the work on the drive ended with an error, and the drive is still there or not.
void MainWindow::drive_work_failed(const QString& id, const QString& not_done, const QString& text) {
    m_close_after_work = false;
    if (!find_drive(id)) {
        forget_writes();
        set_state(State::done);
        show_message(warning_icon(), not_done, text);
        update_drives();
        return;
    }
    notice_after_opening(NoticeKind::warning, text);
    choose_drive(id);
}

// A modal question is rejected when the drive it asks about is another one by then, or may hold another medium, or cannot
// be worked on any more.
void MainWindow::reject_on_change(QDialog& dialog, const Drive& seen, const std::function<bool()>& still_valid) {
    connect(&m_drives, &DriveSource::changed, &dialog, [this, &dialog, seen, still_valid] {
        if (m_drive.id != seen.id || may_hold_another_medium(seen, m_drive) || !still_valid()) {
            dialog.reject();
        }
    });
}

// ---- Renaming a drive ----

bool MainWindow::can_rename_drive(const QList<Drive>& list) const {
    const auto drive = find_in(list, m_drive.id);
    // Only one that was opened and found free of boot files, as one that starts a computer may be found by its name.
    return m_state == State::ready && drive && drive->state == DriveState::usable && !drive->marked_active &&
           !drive->write_protected && !starts_computer() && nameable_file_system(drive->file_system);
}

void MainWindow::rename_drive() {
    const QString id = m_drive.id;
    const QList<Drive> list = listed_drives();
    if (!can_rename_drive(list) || !may_drop_changes(tr("Rename it without writing them?")) || m_drive.id != id ||
        !can_rename_drive(listed_drives())) {
        return;
    }
    const auto found = find_in(list, id);
    const auto file_system = found ? nameable_file_system(found->file_system) : std::nullopt;
    if (!found || !file_system) {
        return;
    }
    const Drive& seen = *found;
    RenameDriveDialog dialog(seen, *file_system, this);
    reject_on_change(dialog, seen, [this] { return can_rename_drive(listed_drives()); });
    if (dialog.exec() != QDialog::Accepted || m_drive.id != id || !can_rename_drive(listed_drives())) {
        return;
    }
    settle_write_failure();
    m_model.set_arrangement({});
    hide_notice();
    set_state(State::renaming);
    show_message(drive_icon(seen), tr("Renaming %1…").arg(drive_name(seen)), {});
    after_readings([this, seen, label = dialog.label()] { m_drives.rename(seen, label); });
}

void MainWindow::drive_renamed(const QString& id) {
    if (id != m_drive.id || m_state != State::renaming) {
        return;
    }
    notice_after_opening(NoticeKind::information, tr("It is renamed. Its files are as they were."));
    choose_drive(id);
    update_drives();
    if (m_close_after_work) {
        close();
    }
}

void MainWindow::drive_rename_failed(const QString& id, DriveError error) {
    if (id != m_drive.id || m_state != State::renaming) {
        return;
    }
    drive_work_failed(id, tr("Not renamed"), rename_error_text(error));
}

// ---- The window itself ----

void MainWindow::closeEvent(QCloseEvent* event) {
    const auto is_busy = [this] {
        return m_state == State::writing || m_state == State::ejecting || m_state == State::preparing ||
               m_state == State::renaming;
    };
    if (is_busy()) {
        event->ignore();
        // Too late to stop once it finishes or is read back, as the window's own button says: it closes after that.
        const bool may_stop = m_state == State::writing && m_stop->isEnabled();
        const QString written = m_drive.id;
        if (may_stop) {
            QMessageBox question(QMessageBox::Question, windowTitle(),
                                 tr("The stick or card is being written. Stop writing? What is written so far "
                                    "stays on it; the window shows the rest still marked."),
                                 QMessageBox::Cancel, this);
            const QPushButton* stop = question.addButton(tr("Stop"), QMessageBox::AcceptRole);
            question.setDefaultButton(QMessageBox::Cancel);
            question.exec();
            if (question.clickedButton() != stop) {
                return;
            }
        }
        // It may have ended while the question was open.
        if (is_busy()) {
            m_close_after_work = true;
            if (may_stop && m_state == State::writing) {
                m_background.request_stop();
            }
            return;
        }
        // A write that ended behind the question does what one that ends after it would, while its drive is still there.
        if (may_stop && m_after_write == AfterWrite::stay_open) {
            if (m_drive.id == written) {
                return;
            }
            // Pulled out since: the page that named what was left out went with it.
            if (!m_not_converted.isEmpty()) {
                tell(NoticeKind::warning, not_converted_text());
            }
        }
        if (may_stop && m_after_write == AfterWrite::eject && m_drive.id == written && find_drive(written)) {
            eject_and_close();
            return;
        }
    }
    if (!std::exchange(m_close_after_work, false)) {
        if (!may_drop_changes(tr("Close Tidystick without writing them?"))) {
            event->ignore();
            return;
        }
        // The drive may have begun to be erased behind the question: the window closes after that.
        if (is_busy()) {
            m_close_after_work = true;
            event->ignore();
            return;
        }
    }
    // What is still on its way asks and opens nothing behind the closed window.
    disconnect(&m_drives, nullptr, this, nullptr);
    m_tag_reader.drop();
    m_background.drop();
    QSettings().setValue(geometry_key, saveGeometry());
    event->accept();
}

void MainWindow::changeEvent(QEvent* event) {
    QMainWindow::changeEvent(event);
    // Its buttons and texts take another width; once the toolbar's own widgets have taken the change in too.
    if (m_toolbar != nullptr && (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange ||
                                 event->type() == QEvent::LanguageChange)) {
        QTimer::singleShot(0, this, [this] {
            fit_toolbar();
            settle_toolbar(0);
        });
    }
    // Other programs may have changed the drive while the user was there.
    if (event->type() == QEvent::ActivationChange && isActiveWindow() && m_state == State::ready && !has_changes()) {
        read_drive_again();
    }
    // An audio preview does not follow the window to another program: it pauses when the window loses focus, and
    // Play goes on from there.
    if (event->type() == QEvent::ActivationChange && !isActiveWindow()) {
        m_preview->pause();
    }
}

bool MainWindow::can_show_info(const QList<Drive>& list) const {
    return (m_state == State::ready || m_state == State::unusable) && find_in(list, m_drive.id).has_value();
}

void MainWindow::show_info() {
    const QList<Drive> list = listed_drives();
    const auto drive = find_in(list, m_drive.id);
    if (!can_show_info(list) || !drive) {
        return;
    }
    InfoDialog dialog({.drive = *drive, .details = m_drives.details(drive->id)}, m_info_readers, this);
    // It tells what is true now: the free space comes late, and a drive pulled out or another chosen ends it.
    connect(&m_drives, &DriveSource::changed, &dialog, [this, &dialog, id = drive->id] {
        const auto now = find_drive(id);
        if (!now || m_drive.id != id) {
            dialog.reject();
            return;
        }
        dialog.update_drive(*now, m_drives.details(id));
    });
    dialog.exec();
}

void MainWindow::show_about() {
    AboutDialog dialog(this);
    dialog.exec();
}

} // namespace tidystick
