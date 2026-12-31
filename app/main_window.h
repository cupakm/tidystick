// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "background.h"
#include "drive.h"
#include "drive_model.h"
#include "drive_view.h"
#include "held_files.h"
#include "info_dialog.h"
#include "write_drive.h"

#include <QMainWindow>
#include <QMessageBox>
#include <QSet>

#include <array>
#include <functional>
#include <future>
#include <optional>
#include <set>
#include <utility>
#include <vector>

class QDialog;

class QAction;
class QComboBox;
class QFrame;
class QLabel;
class QMenu;
class QProgressBar;
class QPushButton;
class QStackedWidget;
class QToolBar;

namespace tidystick {

class AudioPreviewBar;

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(DriveSource& drives, QWidget* parent = nullptr);
    ~MainWindow() override;
    Q_DISABLE_COPY_MOVE(MainWindow)

    [[nodiscard]] DriveModel& model() { return m_model; }

    // What the window says at each step of a write; from the first change of the drive on, not to unplug it.
    [[nodiscard]] static QString text_of(const WriteProgress& progress);
    // What the window says of the space of a drive whose free space is known, with the room its list takes.
    [[nodiscard]] static QString space_text(const Drive& drive, const PlanRoom& room);

signals:
    // A reading again of the drive has been looked at, whether it changed the list or not.
    void drive_read_again();

protected:
    void closeEvent(QCloseEvent* event) override;
    void changeEvent(QEvent* event) override;

private:
    // What the window is doing; everything the user may do follows from it.
    enum class State {
        no_drive,   // nothing is plugged in, or nothing chosen
        opening,    // the drive is being mounted or read
        unusable,   // the drive cannot be changed or opened
        ready,      // the list can be changed
        collecting, // dropped files are being looked at
        looking,    // what is on the drive is being counted, before it is erased
        preparing,
        renaming,
        writing,
        ejecting,
        done,       // safe to unplug
    };

    enum class NoticeKind { information, warning };

    // What a part of the notice tells of: once that is out of date, it alone goes.
    enum class NoticeAbout {
        drive,      // what a reading of the drive warns of, and what its trash holds
        numbering,  // what the last command for numbers left as it was
        converting, // the same of the last command to convert
        adding,     // what the last files dropped or chosen left out
        other,
    };

    struct NoticePart {
        NoticeAbout about;
        NoticeKind kind;
        QString text;
    };

    // What a window closed during a write does once it has ended: as before Write and Eject were split it ends ejected,
    // but a write that failed, left audio files out or could not be read back keeps it open with the outcome.
    enum class AfterWrite { eject, stay_open, close };

    // The drive and the list a question was asked about.
    struct AskedAbout {
        QString drive;
        quint64 list = 0;
    };

    // What the free space's slot can say, the indexes of space_texts().
    enum SpaceText : std::size_t {
        free_of_all_text,
        too_large_text,
        after_writing_text,
        no_room_text,
        too_many_files_text,
        space_text_kinds
    };

    void make_toolbar();
    QWidget* make_list_page();
    QWidget* make_message_page();
    QWidget* make_progress();
    void make_actions();
    void make_menus();

    void set_state(State state);
    void update_actions();
    // The bar at the bottom while an audio file is chosen; disabled and stopped for anything else.
    void update_preview(const std::vector<int>& chosen);
    void update_space();
    // Every text of the free space's slot, so that the slot is made as wide as the widest of them.
    [[nodiscard]] static std::array<QString, space_text_kinds> space_texts(const QString& size, const QString& of = {});
    // The toolbar never narrower than its buttons: its free space slot sized for the longest text.
    void fit_toolbar();
    void settle_toolbar(int pass);
    void update_drives();
    // The drive in the window is no longer in `list`: goes to another one. `waited`: UDisks was away before.
    void leave_drive(const QList<Drive>& list, bool waited);
    void show_message(const QIcon& icon, const QString& title, const QString& text);
    // The drive can only be ejected or read again.
    void show_unusable(const QIcon& icon, const QString& title, const QString& text);
    // One whose list cannot be read as it is damaged: its message says to prepare it anew.
    void offer_prepare_if_damaged(const Error& error);
    // The same for one that must not be changed; it can be prepared anew unless it takes no writes.
    void show_locked(const QString& reason);
    // The title of the page of a drive that cannot be used: left as it is, or written in part.
    [[nodiscard]] QString left_title() const;
    // Of marks that were dropped, or that no write took: none of them is on the drive, or only a part.
    [[nodiscard]] QString marks_not_written_text() const;
    // The user gave up what the last write could not take, or it is on the drive by now. A fault of the drive stays, and
    // so does a write that left something for the next one to finish.
    void settle_write_failure();
    // Another drive, or this one erased or ejected: nothing the writes before did is said of it.
    void forget_writes();
    void show_notice(NoticeKind kind, const QString& text, NoticeAbout about = NoticeAbout::other);
    // One paragraph a part, under those on view when `append`; a warning's icon when one of them warns.
    void show_notice_parts(const QList<NoticePart>& parts, bool append);
    void draw_notice();
    // A command changed the list: takes its own earlier notice and the drive's warnings out, and puts in the warnings
    // that still hold. The rest stays, what came of a write above all.
    void renew_notice(NoticeAbout about);
    // Shown with whatever comes of opening the drive.
    void notice_after_opening(NoticeKind kind, const QString& text);
    void hide_notice();
    // In a message box, with names shown as they are written, never read as HTML.
    void tell(NoticeKind kind, const QString& text);
    // Asks a question that has Cancel, the default, with one button beside it that goes on; true when that was pressed.
    [[nodiscard]] static bool goes_on(QMessageBox& question, const QString& action, QMessageBox::ButtonRole role);
    // What a fresh reading of the drive brings as its part of the notice.
    [[nodiscard]] std::optional<NoticePart> drive_warnings() const;

    // Those the user sees: sticks and cards, external hard disks when he asks for them.
    [[nodiscard]] QList<Drive> listed_drives() const;
    void show_disks(bool shown);
    [[nodiscard]] static std::optional<Drive> find_in(const QList<Drive>& list, const QString& id);
    [[nodiscard]] std::optional<Drive> find_drive(const QString& id) const;
    [[nodiscard]] bool has_changes() const;
    [[nodiscard]] bool has_titles_to_ask() const;
    [[nodiscard]] bool is_working() const;
    // Asks when something is marked; true: go on. The drive may have become another one meanwhile.
    [[nodiscard]] bool may_drop_changes(const QString& question);

    void choose_drive(const QString& id);
    // Mounts and reads it; the list there is, if any, is carried over.
    void open_drive();
    void show_no_drive();
    [[nodiscard]] QString ejected_elsewhere_text() const;
    [[nodiscard]] static QString taken_out_text(const QString& name);
    // The drive in the window is still listed under its id, but may hold another medium: shows what is in it now.
    void follow_medium(const Drive& now);
    // The window was to close once the drive opened anew is ejected, and the drive cannot be opened: closes it, after an
    // eject where the drive that was written is still there. False when it was not to close or the drive can be opened.
    bool closes_instead(const std::optional<Drive>& now);
    // Once a drive in doubt has answered to its opening: false when what is in it now led to another page.
    [[nodiscard]] bool medium_settled();
    void show_ejected_elsewhere();
    // UDisks is away, most often for a moment: the list and its marks stay until it tells whether the drive is the same.
    void wait_for_service();
    // The same after a write that went through: its outcome is told on the page, and beside the list once it is back.
    void wait_after_write();
    void tell_written_after_opening();
    // That the list is on the drive, and, with written_notes(), what else the write has to say of it.
    [[nodiscard]] static QString written_text(const QString& name, bool ready_to_eject);
    [[nodiscard]] QString written_with_notes(const QString& name, bool ready_to_eject) const;
    // A warning where songs were left out.
    [[nodiscard]] NoticeKind written_kind() const;
    void show_written_notes();
    [[nodiscard]] static QString not_everything_written_text();
    // Asks what is read behind the list to end and lets go of the preview's file. Ready once they, and those the details window
    // left, read the drive no more; m_background is not among them.
    [[nodiscard]] std::vector<std::shared_future<void>> end_readings();
    // Asks the readings of the drive to end and goes on once none reads any more: at once, or through the event loop, as
    // a reading can hang on a failing drive. Forgotten when the readings are dropped anew.
    void after_readings(std::function<void()> then);
    // `asked`: by the user, not as the window came to the front.
    void read_drive_again(bool asked);
    void use_reading(std::expected<DriveReading, Error> reading, bool keep_changes);
    // The list and what goes with it, both empty where no drive is shown.
    void set_list(Arrangement arrangement, Leftovers leftovers);
    // Of a reading that found the list as it is.
    void use_leftovers(Leftovers leftovers, bool compare_anew);
    // Whose clusters TIDYSTK.TMP is on, for the space text, where one is there.
    void compare_leftovers();
    void read_tags();
    // What is read behind the list: the titles, and that.
    void drop_list_readings();
    // `notices`: what is to be told of the same adding already.
    void collect_files(const std::vector<std::filesystem::path>& paths, int folder, int row, QStringList notices);
    void use_incoming(const Incoming& incoming, int folder, int row, QStringList notices);
    // Of a wish the list could not take any more, as it was read again or closed meanwhile: beside the list, at once or
    // when it is back.
    void tell_with_list(const QStringList& texts, NoticeAbout about);
    // The same of files, also on the page in the list's place.
    void tell_not_added(const QStringList& notices);
    [[nodiscard]] static QString on_drive_already_text();
    [[nodiscard]] static QString not_added_text();
    [[nodiscard]] static QString nothing_added_text();
    void add_files();
    void add_folder();
    // Chosen in a dialog opened over what was asked about.
    void add_chosen(const QStringList& names, const AskedAbout& asked);
    [[nodiscard]] AskedAbout asked_about() const;
    // True while the window shows the drive and list a question was asked about. Another list of that drive is told by
    // `tell_list_changed`; another drive ends without a word.
    [[nodiscard]] bool still_asked_about(const AskedAbout& asked, const std::function<void()>& tell_list_changed);
    // Where the menu's additions go: the chosen folder, else behind the chosen entry, else the end.
    [[nodiscard]] std::pair<int, int> place_to_add() const;
    void sort(SortKey key);
    // Numbers before the names, or off them, in the folder that is sorted; says what was left as it is.
    void number_names(Numbering how);
    void rename_chosen();
    // The chosen songs, and those in the chosen folders, are marked to be converted; says what was left out.
    void convert(AudioFormat target);
    void edit_conversion_settings();
    // The settings this window shows sizes by and converts by.
    void use_conversion_settings(const ConversionSettings& settings);
    // What the question before a write says of the conversions, by format, and of the originals that go.
    [[nodiscard]] QStringList conversions_text() const;
    // Songs left as they are, by the format each is in already: "3 audio files in MP3 already".
    [[nodiscard]] static QStringList converted_already_texts(const std::map<AudioFormat, int>& songs);
    [[nodiscard]] static QString left_as_they_are_text(const QStringList& reasons);
    // What the last write that went through could not convert, said after its outcome.
    [[nodiscard]] QString not_converted_text() const;
    // That, and what it did not have to convert.
    [[nodiscard]] QStringList written_notes() const;
    [[nodiscard]] int folder_to_sort() const;
    // What the user is asked before entries are deleted: a sentence, and the paths.
    [[nodiscard]] QString deletions_text() const;
    [[nodiscard]] QStringList deletions_list() const;
    void write();
    void use_progress(const WriteProgress& progress);
    void use_write_result(const std::expected<WriteCounts, Error>& result);
    // The outcomes of a write that tell of kept marks.
    [[nodiscard]] static QString changed_meanwhile_text();
    [[nodiscard]] static QString stopped_text();
    // One read-back for both ways a write ends: a failed one first gives the write's outcome, then the read error.
    void read_back_after_write(const std::optional<Error>& write_error);
    // What the end of the write on that drive means for a close, noted or yet to come. `read_back`: the reading after it
    // went well.
    void after_write(bool failed, bool read_back, const QString& id);
    // The page of a read-back that failed: the write's outcome first, that of a good one too, then why the drive could
    // not be read -- once, when the re-read found the same reason.
    void read_back_failed(const std::optional<Error>& write_error, const Error& read_error);
    void eject();
    void eject_after_changes();
    // The page at the end of the work on a drive, which stays shown until a drive is plugged in or chosen; what was
    // known of its writes and its list go.
    void show_done(const QIcon& icon, const QString& title, const QString& text);
    // "Prepare for player": what is on the drive is counted, the user asked, and counted once more right before.
    void prepare();
    // The list is passed in where one is at hand already, so it is not read and copied again for every question.
    [[nodiscard]] bool can_prepare(const QList<Drive>& list) const;
    [[nodiscard]] bool starts_computer() const;
    void look(const std::function<void(const std::optional<HeldFiles>&)>& then);
    void ask_to_prepare(const std::optional<HeldFiles>& held, const std::optional<Preparation>& asked_before);
    // "Rename drive...": the drive gets a new name, its files are not touched.
    void rename_drive();
    [[nodiscard]] bool can_rename_drive(const QList<Drive>& list) const;
    void drive_renamed(const QString& id);
    void drive_rename_failed(const QString& id, DriveError error);
    void drive_prepared(const QString& id);
    void drive_prepare_failed(const QString& id, DriveError error);
    // What preparing and renaming share: the work went through.
    void drive_work_done(const QString& id, const QString& text);
    // What preparing and renaming share: the work ended with an error, on a drive that is still there or not.
    void drive_work_failed(const QString& id, const QString& not_done, const QString& text);
    // A modal question is rejected when the drive it asks about is another one, may hold another medium or cannot be
    // worked on any more.
    void reject_on_change(QDialog& dialog, const Drive& seen, const std::function<bool()>& still_valid);
    void drive_mounted(const QString& id, const QString& mount_point);
    void drive_mount_failed(const QString& id, DriveError error);
    // The window closes once the drive is ejected.
    void eject_and_close();
    void drive_ejected(const QString& id);
    void drive_eject_failed(const QString& id, DriveError error);
    void show_about();
    // The details of the chosen drive, for those who want them: nothing is mounted or written.
    void show_info();
    [[nodiscard]] bool can_show_info(const QList<Drive>& list) const;

    DriveSource& m_drives;
    DriveModel m_model;
    // Beside the list, of the same reading.
    Leftovers m_leftovers;
    // The same before TIDYSTK.TMP was compared with the files.
    Leftovers m_leftovers_as_read;
    Background m_background;
    // Waits for the titles' reader, which is to be gone before it.
    Background m_leftover_reader;
    Background m_tag_reader;
    Background m_info_reader;
    State m_state = State::no_drive;
    // The drive in the window, also while it is gone or ejected.
    Drive m_drive;
    QString m_mount_point;
    bool m_tags_read = false;
    // The entries whose titles were asked for, of the list with that number.
    std::set<int> m_tags_asked;
    quint64 m_tags_asked_list = 0;
    // What was said last of songs marked for a format they turned out to have.
    QString m_told_converted_already;
    // The last write that began to change this drive went through.
    bool m_wrote = false;
    // A write began to change this drive, whatever came of it.
    bool m_changed_drive = false;
    // The write that ended half way did so by a fault of the drive itself.
    bool m_drive_failed = false;
    bool m_shows_disks = false;
    bool m_close_after_work = false;
    // Of the write that ended last.
    AfterWrite m_after_write = AfterWrite::close;
    // Where the drive cannot be used: whether preparing it anew helps.
    bool m_offers_prepare = false;
    // The write that runs has begun to change the drive.
    bool m_write_began = false;
    // Why the last write that began to change this drive ended half way; empty once one has gone through, or once it is
    // settled.
    QString m_write_failure;
    // The kernel counted a new medium in the drive's place: marks stay only when the next reading finds the files as they
    // were.
    bool m_medium_in_doubt = false;
    // The window was to close after a write, but the drive is being opened anew: it is ejected as soon as that ends.
    bool m_ejects_once_open = false;
    // The page of wait_for_service() is shown.
    bool m_waits_for_service = false;
    // Its files tell that it starts a computer.
    bool m_has_boot_files = false;
    QString m_notice_after_opening;
    NoticeKind m_kind_after_opening = NoticeKind::warning;
    // For the notice beside the list, when that is back.
    QList<NoticePart> m_told_with_list;
    QSet<QString> m_mounting;
    // Of these the drives whose opening was asked for before UDisks went away.
    QSet<QString> m_cut_off_openings;

    QComboBox* m_drive_box = nullptr;
    QLabel* m_space = nullptr;
    QProgressBar* m_space_bar = nullptr;
    QWidget* m_space_slot = nullptr;
    QStackedWidget* m_pages = nullptr;
    QWidget* m_list_page = nullptr;
    QWidget* m_message_page = nullptr;
    QLabel* m_message_icon = nullptr;
    QLabel* m_message_title = nullptr;
    QLabel* m_message_text = nullptr;
    QWidget* m_message_button = nullptr;
    QWidget* m_message_prepare = nullptr;
    QFrame* m_notice = nullptr;
    QLabel* m_notice_icon = nullptr;
    QLabel* m_notice_text = nullptr;
    DriveView* m_view = nullptr;
    QLabel* m_hint = nullptr;
    QWidget* m_progress_row = nullptr;
    QLabel* m_progress_text = nullptr;
    QProgressBar* m_progress = nullptr;
    QPushButton* m_stop = nullptr;
    AudioPreviewBar* m_preview = nullptr;
    QMenu* m_sort_menu = nullptr;
    QMenu* m_convert_menu = nullptr;
    // The source names of the songs the last write could not convert and left out.
    QStringList m_not_converted;
    // Those it was to convert and left as they are, being in the format already: what the list knew as it began, and what it
    // found itself.
    std::map<AudioFormat, int> m_left_as_they_are;
    QToolBar* m_toolbar = nullptr;
    QList<NoticePart> m_notice_parts;
    // Notices append while a write and its read-back are on; otherwise a new notice replaces the old.
    bool m_notice_appends = false;

    QAction* m_write_action = nullptr;
    QAction* m_eject_action = nullptr;
    QAction* m_read_again_action = nullptr;
    QAction* m_prepare_action = nullptr;
    QAction* m_rename_drive_action = nullptr;
    QAction* m_info_action = nullptr;
    QAction* m_show_disks_action = nullptr;
    QAction* m_quit_action = nullptr;
    QAction* m_undo_action = nullptr;
    QAction* m_redo_action = nullptr;
    QAction* m_add_files_action = nullptr;
    QAction* m_add_folder_action = nullptr;
    QAction* m_up_action = nullptr;
    QAction* m_down_action = nullptr;
    QAction* m_delete_action = nullptr;
    QAction* m_rename_action = nullptr;
    QAction* m_empty_trash_action = nullptr;
    QAction* m_sort_name_action = nullptr;
    QAction* m_sort_track_action = nullptr;
    QAction* m_sort_date_action = nullptr;
    QAction* m_number_action = nullptr;
    QAction* m_unnumber_action = nullptr;
    // The toolbar's button with the Convert menu, greyed while nothing chosen holds a song; the Edit menu has the menu
    // itself.
    QAction* m_convert_action = nullptr;
    // In the menu while the program ffmpeg is missing: what to install.
    QAction* m_ffmpeg_missing_action = nullptr;
    // In the order of conversion_targets.
    std::array<QAction*, conversion_targets.size()> m_convert_actions{};
    QAction* m_conversion_settings_action = nullptr;
    QAction* m_about_action = nullptr;
    QAction* m_manual_action = nullptr;
    QAction* m_website_action = nullptr;
};

} // namespace tidystick
