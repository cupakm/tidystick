// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "drive.h"
#include "find_drives.h"

#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QDebug>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QMetaObject>
#include <QPointer>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <exception>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace tidystick {

using namespace Qt::StringLiterals;

namespace {

// UDisks sends a burst of signals for one stick.
constexpr std::chrono::milliseconds burst{50};
// libdbus takes this for "no limit": flushing a slow stick takes minutes, the password question as long as the user.
constexpr int no_time_limit = std::numeric_limits<int>::max();
// What libdbus takes for "its own default", 25 seconds: enough for UDisks to say what there is.
constexpr int usual_limit = -1;
// Unmounting ends when nothing is mounted; this many rounds without that and something mounts it again and again.
constexpr int most_rounds = 64;
// How many GetManagedObjects answers in a row may come after the limit before the waiting callbacks are told that there
// is no fresh list.
constexpr int most_late_answers = 3;
// How often UDisks is asked again after it went away: a computer without it is not asked for ever.
constexpr int most_absence_tries = 5;
// How often a drive is tried again after its old mount: some seconds in all.
constexpr int most_settling_tries = 3;

constexpr auto object_manager = "org.freedesktop.DBus.ObjectManager"_L1;
constexpr auto properties = "org.freedesktop.DBus.Properties"_L1;
constexpr auto error_prefix = "org.freedesktop.UDisks2.Error."_L1;
// The type Block.Format is given to leave no file system.
constexpr auto empty_name = "empty"_L1;

std::optional<FreeSpace> space_at(const QString& mount_point) {
    const QByteArray place = QFile::encodeName(mount_point);
    struct stat folder{};
    struct stat above{};
    struct statvfs space{};
    // Unmounted meanwhile, the folder belongs to the file system above it.
    if (stat(place.constData(), &folder) != 0 || stat((place + "/..").constData(), &above) != 0 ||
        folder.st_dev == above.st_dev || statvfs(place.constData(), &space) != 0) {
        return std::nullopt;
    }
    return FreeSpace{.bytes = static_cast<qint64>(space.f_bavail * space.f_frsize), .cluster_bytes = static_cast<qint64>(space.f_frsize)};
}

// Whether this user may write to the mount; unknown (nullopt) when the path is gone, which is no other user's.
std::optional<bool> open_to_this_user(const QString& mount_point) {
    // A read-only file system (EROFS) is no other user's; only a refusal of rights is no.
    if (access(QFile::encodeName(mount_point).constData(), W_OK | X_OK) == 0) {
        return true;
    }
    switch (errno) {
    case EROFS:
        return true;
    case ENOENT:
    case ENOTDIR:
    case ENODEV:
        return std::nullopt;
    default:
        return false;
    }
}

// What any UDisks call's error means; what is special to one is asked before.
DriveError meaning_of(const QDBusError& error) {
    const auto is = [&](std::initializer_list<QDBusError::ErrorType> types) {
        return std::ranges::contains(types, error.type());
    };
    if (is({QDBusError::ServiceUnknown, QDBusError::NoReply, QDBusError::Disconnected})) {
        return DriveError::no_service;
    }
    if (is({QDBusError::UnknownObject, QDBusError::UnknownInterface, QDBusError::UnknownMethod})) {
        return DriveError::gone;
    }
    if (is({QDBusError::AccessDenied})) {
        return DriveError::not_allowed;
    }
    const QString name = error.name();
    if (!name.startsWith(error_prefix)) {
        return DriveError::failed;
    }
    const QStringView kind = QStringView(name).sliced(error_prefix.size());
    if (kind == "DeviceBusy"_L1 || kind == "AlreadyUnmounting"_L1) {
        return DriveError::busy;
    }
    if (kind == "NotAuthorized"_L1 || kind == "NotAuthorizedCanObtain"_L1) {
        return DriveError::not_allowed;
    }
    if (kind == "NotAuthorizedDismissed"_L1 || kind == "Cancelled"_L1) {
        return DriveError::cancelled;
    }
    if (kind == "MountedByOtherUser"_L1) {
        return DriveError::other_user;
    }
    return DriveError::failed;
}

// The meaning once the old contents are gone: none of the errors that promise the opposite.
DriveError meaning_after_loss(const QDBusError& error) {
    const DriveError meaning = meaning_of(error);
    // Not "a || b ? meaning : failed": GCC 14.2 (Debian 13) turns that condition round here from -O2 on.
    if (meaning == DriveError::gone) {
        return DriveError::gone;
    }
    return meaning == DriveError::no_service ? DriveError::no_service : DriveError::failed;
}

// UDisks is there but took too long.
bool is_late(const QDBusMessage& answer) {
    const QDBusError::ErrorType type = QDBusError(answer).type();
    return type == QDBusError::NoReply || type == QDBusError::Timeout || type == QDBusError::TimedOut;
}

bool is_udisks_error(const QDBusError& error, QLatin1StringView kind) {
    return error.name() == error_prefix + kind;
}

// Whether the running kernel does not know this kind of file system. Asked after a mount only, as mounting loads what is
// not loaded yet; an update of the system may have taken the old kernel's modules away. No when it is not known.
bool lacks_file_system(const QString& list_file, const QString& file_system) {
    QFile file(list_file);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    // A tab before each name, and "nodev" before the tab of those on no device.
    const QByteArrayList lines = file.readAll().split('\n');
    return std::ranges::none_of(lines, [name = file_system.toLatin1()](const QByteArray& line) {
        return line.split('\t').last() == name;
    });
}

// Why this drive must not be erased.
std::optional<DriveError> objection(const Drive& seen, const FoundDrive& found) {
    if (found.drive_path.isEmpty() || found.drive.write_protected) {
        return DriveError::locked;
    }
    // The same drive, filled as it was: only mounting may have changed it.
    Drive as_seen = found.drive;
    as_seen.mount_point = seen.mount_point;
    as_seen.old_mount = seen.old_mount;
    as_seen.free_space = seen.free_space;
    // What mounting hides or shows of one another; the mark itself is compared by marked_active.
    constexpr std::array by_mounting{DriveReason::none, DriveReason::mounted_read_only, DriveReason::active_partition};
    if (std::ranges::contains(by_mounting, seen.reason) && std::ranges::contains(by_mounting, found.drive.reason)) {
        as_seen.state = seen.state;
        as_seen.reason = seen.reason;
    }
    return as_seen == seen ? std::nullopt : std::optional(DriveError::changed);
}

// Why this drive must not be renamed to `label`.
std::optional<DriveError> rename_refusal(const Drive& seen, const FoundDrive& found, const QString& label) {
    if (const auto error = objection(seen, found)) {
        return error;
    }
    // Not a drive that is warned of or locked, so a card that starts a computer is not renamed on its mounting alone.
    const auto file_system = nameable_file_system(found.drive.file_system);
    if (seen.state != DriveState::usable || found.drive.state != DriveState::usable || found.files_path.isEmpty() ||
        !file_system) {
        return DriveError::locked;
    }
    if (fitted_label(label, *file_system) != label) {
        return DriveError::bad_name;
    }
    return std::nullopt;
}

QLatin1StringView type_name(FileSystemKind kind) {
    return kind == FileSystemKind::exfat ? exfat_name : fat_name;
}

// What Manager.CanFormat answers: whether it can, and the program that is missing.
bool can_format(const QDBusMessage& answer) {
    const auto structure = answer.arguments().value(0).value<QDBusArgument>();
    bool can = false;
    QString missing;
    structure.beginStructure();
    structure >> can >> missing;
    structure.endStructure();
    return can;
}

QDBusMessage ask_for_objects() {
    return QDBusMessage::createMethodCall(QLatin1StringView(udisks::service), QLatin1StringView(udisks::root),
                                          object_manager, u"GetManagedObjects"_s);
}

// What a mount has behind it: how often an old mount was closed for it, and how often it was tried again since.
struct MountProgress {
    int closed = 0;
    int tried_again = 0;
};

Objects objects_in(const QDBusMessage& answer) {
    return qdbus_cast<Objects>(answer.arguments().value(0));
}

} // namespace

class DrivesPrivate : public QObject {
    Q_OBJECT

public:
    DrivesPrivate(DriveSources given, Drives* owner);
    ~DrivesPrivate() override;
    Q_DISABLE_COPY_MOVE(DrivesPrivate)

    const QList<Drive>& list() const {
        return drives;
    }

    DriveService state() const {
        return service;
    }

    std::optional<DriveDetails> details(const QString& id) const {
        const auto found = details_by_id.find(id);
        return found == details_by_id.end() ? std::nullopt : std::optional(*found);
    }

    // What runs after a reading: `fresh` when the list is at least as new as the call that asked for it. When it is not,
    // UDisks answered too late again and again: the list is an old one, and another drive may have taken the place of
    // one in it, under the same names.
    using AfterRead = std::function<void(bool fresh)>;

    // Reads again what UDisks tells, then runs `then`.
    void read(AfterRead then = {});
    void mount(const QString& id);
    void eject(const QString& id);
    void prepare(const Drive& seen, const Preparation& preparation);
    void rename(const Drive& seen, const QString& label);

private slots:
    void read_soon();

private:
    using FailSignal = void (Drives::*)(const QString&, DriveError);
    using DoneSignal = void (Drives::*)(const QString&);
    using FoundJob = std::function<void(const FoundDrive&)>;

    DriveSources sources;
    Drives* owner;
    QList<Drive> drives;
    QHash<QString, DriveDetails> details_by_id;
    DriveService service = DriveService::starting;
    QTimer after_burst;
    // The ids being mounted, ejected, prepared or renamed.
    QSet<QString> in_work;
    // Those being ejected, prepared or renamed: asking them for their space would keep them in use.
    QSet<QString> left_alone;
    // Those whose contents or name are being changed.
    QSet<QString> erasing;

    // What a thread still asking a drive hands its answer to; nobody once this object is gone.
    struct Receiver {
        std::mutex mutex;
        DrivesPrivate* drives = nullptr;
    };

    std::shared_ptr<Receiver> receiver = std::make_shared<Receiver>();

    struct Space {
        QString mount_point;
        std::optional<FreeSpace> free;
        bool asking = false;
        bool ask_again = false;
        std::function<void()> after;
        // The "may this user write there" question about the same mount, on a thread of its own; an eject, prepare
        // or rename waits for it as for the free space, so that a dying stick does not answer busy because of
        // Tidystick itself.
        bool open_asking = false;
    };
    // Which wait the patience timer of each drive belongs to, kept across entries: an old timer must not run a
    // later wait's `then`. (It is not in the Space entry, which an unmount drops.)
    QHash<QString, quint64> waited;

    QHash<QString, Space> spaces;
    // A drive whose "may this user write" answer is still out after the limit is listed read-only until it comes.
    // The mark is about one mount point, the one the question was asked about.
    struct OpenMark {
        QString mount_point;
        Drive as_found;
    };
    QHash<QString, OpenMark> open_asked;
    bool reading = false;
    bool read_again = false;
    // The service went away while it was being read: what it said is out of date.
    bool discard = false;
    QList<AfterRead> after_this_read;
    QList<AfterRead> after_next_read;
    // The list as it was shown last; a job that reads first works on it when it is fresh.
    QList<FoundDrive> last_found;
    // As they were when UDisks went away, until it is back.
    QList<FoundDrive> before_restart;
    // The ids UDisks' present answers give the drives that kept theirs over a restart of it, and those they kept.
    QHash<QString, QString> kept_ids;
    // Those in work when UDisks went away and not known for sure since it is back: that is not to say they are gone.
    QSet<QString> lost_sight_of;
    // GetManagedObjects answers in a row that came after the limit.
    int late_answers = 0;
    // The mounts of the files listed now, by the whole device's object: each place, and the disk_sequence it was first
    // listed with.
    QHash<QString, QHash<QString, std::optional<quint64>>> seen_mounts;
    // While UDisks is away: the next time it is asked, how often it was asked already, and since when it was there.
    QTimer absence_over;
    int absence_tries = 0;
    QElapsedTimer there_since;

    void owner_changed(bool running);
    // Nothing told: what was known stays, and is not fresh.
    void end_read(std::optional<DriveService> new_service, const QList<FoundDrive>& found);
    void show(DriveService new_service, QList<FoundDrive> found);
    // A restart of UDisks gives every drive another id: one that is the same for sure keeps its own.
    void keep_ids(QList<FoundDrive>& found);
    // The kernel counted a new medium under a mount that was there before: it is not taken for the new one's.
    void hide_old_mounts(QList<FoundDrive>& found);
    // How long the given number of tries has waited for UDisks, the first one's wait doubled with each.
    std::chrono::milliseconds absence_after(int tries) const;
    void ask_when_away_too_long();
    // Runs `question` on a thread of its own and `answered` with what it said here, with nothing when it failed.
    template <typename Answer>
    void ask_apart(std::function<Answer()> question,
                   const std::function<void(const std::optional<Answer>&)>& answered);
    void ask_space(const QString& id);
    // What waited for the drive's answers, when none is still out.
    void answers_came(const QString& id);
    // What waited for the drive's answers, whatever is still out: the patience timer of a wait.
    void go_on_without_answers(const QString& id);
    void space_told(const QString& id, const QString& mount_point, std::optional<FreeSpace> free);
    void send(const QDBusMessage& call, std::function<void(const QDBusMessage&)> answered, int limit = no_time_limit);

    void start_job(const QString& id, FailSignal failed, std::function<void()> job);
    void fail(const QString& id, FailSignal failed, DriveError error);
    // Not in the list, and UDisks is there to tell so.
    bool is_gone(const QString& id) const;
    // What a drive that is not in the list any more is told: gone when it is, no service when that is not known.
    DriveError gone_or_no_service(const QString& id) const;
    // Reads first: a drive pulled out meanwhile is reported as gone, whatever its last call answered.
    void fail_after_read(const QString& id, FailSignal failed, DriveError error);
    // Asks UDisks anew about the drive, as another may have taken its place, and hands it on. The job runs on a list at
    // least as new as this call; when UDisks tells none in time, it fails with no_service.
    void with_drive(const QString& id, FailSignal failed, FoundJob job);
    // The options every UDisks call ends with.
    QVariantMap options() const;
    QDBusMessage call_to(const QString& path, const char* interface, const QString& method,
                         const QVariantList& arguments = {}) const;
    // Asks the drive no more for its space, waits for what is asked already, and goes on.
    void leave_alone(const QString& id, const std::function<void()>& then);
    // Unmounts and closes everything on the drive, or only the part with the files when `files_only`.
    void release(const QString& id, FailSignal failed, const FoundJob& then, int round = 0, bool files_only = false);
    void release_found(const FoundDrive& found, FailSignal failed, const FoundJob& then, int round, bool files_only);
    const Drive* listed(const QString& id) const;
    void end_job(const QString& id);

    void mount_found(const FoundDrive& found, MountProgress progress = {});
    // Unmounts it, then goes on with the mount.
    void close_old_mount(const FoundDrive& found, MountProgress progress);
    // After an old mount a failure may pass by itself: whether it is tried again.
    bool mount_later(const QString& id, MountProgress progress);
    // Whether the medium was counted anew while it was being mounted, so that it is mounted anew.
    bool mounts_anew(const QString& id, MountProgress progress);
    // Mounted by somebody else.
    void finish_mounted(const QString& id, const QString& mount_point, MountProgress progress);
    void finish_mount(const QString& id, MountProgress progress);
    // The "may this user write" answer that came after the limit reported the mount already, about `mount_point`.
    void open_answer(const QString& id, const QString& mount_point, bool open);
    void prepare_found(const Drive& seen, const FoundDrive& found, const Preparation& preparation);
    void erase(const Drive& seen, const FoundDrive& found, const Preparation& preparation);
    void make_table(const FoundDrive& found, const Preparation& preparation, bool contents_gone);
    void make_partition(const FoundDrive& found, const Preparation& preparation);
    // with_drive() for a prepare that has changed the drive: another card may be in the reader by now, also under the
    // same id.
    void with_same_medium(const FoundDrive& before, FoundJob job);
    // UDisks has made what was asked of the drive's contents or name: done, unless the drive is listed no more.
    void finish_changed(const QString& id, FailSignal failed, DoneSignal done);
    void rename_found(const Drive& seen, const FoundDrive& found, const QString& label);
    void set_label(const Drive& seen, const FoundDrive& found, const QString& label);
    void switch_off(const FoundDrive& found);
    void finish_eject(const QString& id);
};

DrivesPrivate::DrivesPrivate(DriveSources given, Drives* owner) : sources(std::move(given)), owner(owner) {
    receiver->drives = this;
    if (!sources.space) {
        sources.space = space_at;
    }
    if (!sources.open_to_user) {
        sources.open_to_user = open_to_this_user;
    }
    after_burst.setSingleShot(true);
    after_burst.setInterval(burst);
    connect(&after_burst, &QTimer::timeout, this, [this] { read(); });
    absence_over.setSingleShot(true);
    connect(&absence_over, &QTimer::timeout, this, [this] {
        ++absence_tries;
        read();
    });

    const QString name = QLatin1StringView(udisks::service);
    const QString root = QLatin1StringView(udisks::root);
    auto* watcher = new QDBusServiceWatcher(name, sources.bus, QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(watcher, &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this](const QString&, const QString&, const QString& now) { owner_changed(!now.isEmpty()); });
    for (const auto& signal : {u"InterfacesAdded"_s, u"InterfacesRemoved"_s}) {
        // NOLINTNEXTLINE(readability-suspicious-call-argument): in Qt's order
        sources.bus.connect(name, root, object_manager, signal, this, SLOT(read_soon()));
    }
    // From every object.
    // NOLINTNEXTLINE(readability-suspicious-call-argument): in Qt's order
    sources.bus.connect(name, {}, properties, u"PropertiesChanged"_s, this, SLOT(read_soon()));
    QMetaObject::invokeMethod(this, [this] { read(); }, Qt::QueuedConnection);
}

DrivesPrivate::~DrivesPrivate() {
    const std::scoped_lock lock(receiver->mutex);
    receiver->drives = nullptr;
}

// A thread of its own, not one of a pool a dying drive would fill, and not waited for at the end of the program.
template <typename Answer>
void DrivesPrivate::ask_apart(std::function<Answer()> question,
                              const std::function<void(const std::optional<Answer>&)>& answered) {
    const auto tell = [to = receiver, answered](const std::optional<Answer>& answer) {
        const std::scoped_lock lock(to->mutex);
        if (to->drives != nullptr) {
            QMetaObject::invokeMethod(to->drives, [answered, answer] { answered(answer); }, Qt::QueuedConnection);
        }
    };
    try {
        std::thread([question = std::move(question), tell] {
            std::optional<Answer> answer;
            try {
                answer = question();
            } catch (const std::exception& error) {
                qWarning() << "asking a drive:" << error.what();
            }
            tell(answer);
        }).detach();
    } catch (const std::system_error& error) {
        qWarning() << "no thread to ask a drive:" << error.what();
        tell(std::nullopt);
    }
}

void DrivesPrivate::send(const QDBusMessage& call, std::function<void(const QDBusMessage&)> answered, int limit) {
    if (!sources.bus.isConnected()) {
        // Such a call would never be answered.
        const auto refusal = QDBusMessage::createError(QDBusError::Disconnected, u"no bus"_s);
        QMetaObject::invokeMethod(
            this, [answered = std::move(answered), refusal] { answered(refusal); }, Qt::QueuedConnection);
        return;
    }
    auto* watcher = new QDBusPendingCallWatcher(sources.bus.asyncCall(call, limit), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [answered = std::move(answered)](QDBusPendingCallWatcher* finished) {
                finished->deleteLater();
                answered(finished->reply());
            });
}

void DrivesPrivate::owner_changed(bool running) {
    if (running) {
        read();
        return;
    }
    discard = reading;
    show(DriveService::missing, {});
}

void DrivesPrivate::read_soon() {
    // Not started anew by each signal: a drive that keeps changing must not hold the list back.
    if (!after_burst.isActive()) {
        after_burst.start();
    }
}

void DrivesPrivate::read(AfterRead then) {
    if (then) {
        after_next_read.append(std::move(then));
    }
    if (reading) {
        read_again = true;
        return;
    }
    reading = true;
    after_this_read = std::exchange(after_next_read, {});
    const auto answered = [this](const QDBusMessage& answer) {
        if (is_late(answer)) {
            if (late_answers < most_late_answers) {
                ++late_answers;
                // The answer came after the limit: the list is not as new as this call. Keep the callbacks for the
                // next shown list, bounded, so that a service that only ever answers late cannot hold them forever.
                after_next_read = after_this_read + after_next_read;
                after_this_read.clear();
                reading = false;
                // Nothing is shown from it, so a service gone meanwhile has nothing left to drop: the next read shows.
                discard = false;
                std::exchange(read_again, false);
                read_soon();
            } else {
                late_answers = 0;
                end_read(std::nullopt, {});
                read_soon();
            }
        } else if (answer.type() == QDBusMessage::ErrorMessage) {
            late_answers = 0;
            end_read(DriveService::missing, {});
        } else {
            late_answers = 0;
            end_read(DriveService::ready, find_drives(objects_in(answer), sources));
        }
    };
    send(ask_for_objects(), answered, usual_limit);
}

void DrivesPrivate::end_read(std::optional<DriveService> new_service, const QList<FoundDrive>& found) {
    reading = false;
    const bool outdated = std::exchange(discard, false);
    const bool fresh = new_service && !outdated;
    // Queued, so that each is dropped when a slot of the one before deletes the Drives object.
    for (auto& then : std::exchange(after_this_read, {})) {
        QMetaObject::invokeMethod(this, [then = std::move(then), fresh] { then(fresh); }, Qt::QueuedConnection);
    }
    if (std::exchange(read_again, false)) {
        read();
    }
    if (fresh) {
        show(*new_service, found);
    }
}

void DrivesPrivate::keep_ids(QList<FoundDrive>& found) {
    QHash<QString, QString> kept;
    for (FoundDrive& each : found) {
        const QString told = each.drive.id;
        const auto same = std::ranges::find_if(
            before_restart, [&each](const FoundDrive& before) { return same_medium(before, each); });
        if (same != before_restart.end()) {
            each.drive.id = same->drive.id;
        } else if (const auto known = kept_ids.constFind(told); known != kept_ids.constEnd()) {
            each.drive.id = *known;
        }
        if (each.drive.id != told) {
            kept.insert(told, each.drive.id);
        }
    }
    kept_ids = std::move(kept);
    const QList<FoundDrive> no_longer_awaited = std::exchange(before_restart, {});
    for (const FoundDrive& before : no_longer_awaited) {
        const QString& id = before.drive.id;
        if (in_work.contains(id) && !std::ranges::contains(found, id, [](const FoundDrive& each) { return each.drive.id; })) {
            lost_sight_of.insert(id);
        }
    }
}

void DrivesPrivate::hide_old_mounts(QList<FoundDrive>& found) {
    QHash<QString, QHash<QString, std::optional<quint64>>> seen;
    for (FoundDrive& each : found) {
        Drive& drive = each.drive;
        const auto before = seen_mounts.value(each.whole_path);
        for (const QString& place : std::as_const(each.mount_points)) {
            const auto first = before.value(place, drive.disk_sequence);
            seen[each.whole_path].insert(place, first);
            drive.old_mount = drive.old_mount || first != drive.disk_sequence;
        }
        if (!drive.old_mount) {
            continue;
        }
        drive.mount_point.clear();
        each.details.mount_options.clear();
        // Read-only was that mount, not this medium.
        if (drive.reason == DriveReason::mounted_read_only) {
            drive.state = drive.marked_active ? DriveState::warned : DriveState::usable;
            drive.reason = drive.marked_active ? DriveReason::active_partition : DriveReason::none;
        }
    }
    seen_mounts = std::move(seen);
}

std::chrono::milliseconds DrivesPrivate::absence_after(int tries) const {
    return sources.absence * (1 << tries);
}

void DrivesPrivate::ask_when_away_too_long() {
    // One that dies again and again soon after it was started does not get its tries anew each time.
    if (service == DriveService::ready && there_since.hasExpired(absence_after(most_absence_tries).count())) {
        absence_tries = 0;
    }
    if (!absence_over.isActive() && absence_tries < most_absence_tries) {
        absence_over.start(absence_after(absence_tries));
    }
}

void DrivesPrivate::show(DriveService new_service, QList<FoundDrive> found) {
    if (new_service == DriveService::ready) {
        keep_ids(found);
        hide_old_mounts(found);
        absence_over.stop();
        if (service != DriveService::ready) {
            there_since.start();
        }
    } else {
        if (!last_found.isEmpty()) {
            before_restart = last_found;
        }
        ask_when_away_too_long();
    }
    QList<Drive> new_drives;
    QList<QString> mounted;
    QHash<QString, DriveDetails> new_details;
    for (const FoundDrive& each : std::as_const(found)) {
        new_details.insert(each.drive.id, each.details);
        Drive drive = each.drive;
        if (!drive.mount_point.isEmpty()) {
            mounted.append(drive.id);
            const Space known = spaces.value(drive.id);
            drive.free_space = known.mount_point == drive.mount_point ? known.free : std::nullopt;
        }
        new_drives.append(drive);
    }
    // A drive whose answer is still out stays listed read-only until it comes; beside each mark, the drive as found.
    open_asked.removeIf([&mounted](const auto& entry) { return !mounted.contains(entry.key()); });
    for (Drive& drive : new_drives) {
        if (const auto asked = open_asked.find(drive.id); asked != open_asked.end()) {
            if (asked->mount_point != drive.mount_point) {
                // Remounted since the question was asked: the mark is about another mount.
                open_asked.erase(asked);
                continue;
            }
            asked->as_found = drive;
            if (drive.state != DriveState::locked) {
                drive.state = DriveState::locked;
                drive.reason = DriveReason::mounted_read_only;
            }
        }
    }
    const bool different = new_service != service || new_drives != drives;
    service = new_service;
    drives = new_drives;
    last_found = std::move(found);
    // Told with no signal of its own: a change of the mount options alone is no change of the list.
    details_by_id = std::move(new_details);
    // A drive listed unmounted lost its mount, and with it the space read at the old one: drop the entry, unless an
    // answer about it is still out.
    spaces.removeIf([this](const auto& entry) {
        const Drive* drive = listed(entry.key());
        return !entry.value().asking && !entry.value().open_asking && (drive == nullptr || drive->mount_point.isEmpty());
    });
    for (const QString& id : std::as_const(mounted)) {
        ask_space(id);
    }
    if (different) {
        emit owner->changed();
    }
}

void DrivesPrivate::ask_space(const QString& id) {
    const Drive* drive = listed(id);
    // Not while a job is on the drive: asking its space would keep it in use, and the job's end asks it anyway.
    if (drive == nullptr || drive->mount_point.isEmpty() || left_alone.contains(id) || in_work.contains(id)) {
        return;
    }
    Space& space = spaces[id];
    if (space.asking) {
        space.ask_again = true;
        return;
    }
    space.asking = true;
    space.ask_again = false;
    // Counting the free space of a large stick takes seconds the first time, and for ever on a dying one; the eject,
    // the prepare and the rename of this drive wait for it.
    const QString place = drive->mount_point;
    ask_apart<std::optional<FreeSpace>>([ask = sources.space, place] { return ask(place); },
                                     [this, id, place](const std::optional<std::optional<FreeSpace>>& free) {
                                         space_told(id, place, free.value_or(std::nullopt));
                                     });
}

void DrivesPrivate::answers_came(const QString& id) {
    const auto space = spaces.find(id);
    if (space != spaces.end() && !space->asking && !space->open_asking && space->after) {
        std::exchange(space->after, {})();
    }
}

void DrivesPrivate::go_on_without_answers(const QString& id) {
    if (const auto space = spaces.find(id); space != spaces.end() && space->after) {
        std::exchange(space->after, {})();
    }
}

void DrivesPrivate::space_told(const QString& id, const QString& mount_point, std::optional<FreeSpace> free) {
    {
        Space& space = spaces[id];
        space.asking = false;
        space.mount_point = mount_point;
        space.free = free;
    }
    answers_came(id);
    // Not through a reference held across the continuation above: running it may have rehashed the hash.
    if (const auto space = spaces.find(id); space != spaces.end() && space->ask_again) {
        ask_space(id);
    }
    const auto drive = std::ranges::find(drives, id, &Drive::id);
    if (drive != drives.end() && drive->mount_point == mount_point && drive->free_space != free) {
        drive->free_space = free;
        emit owner->changed();
    }
}

const Drive* DrivesPrivate::listed(const QString& id) const {
    const auto found = std::ranges::find(drives, id, &Drive::id);
    return found == drives.end() ? nullptr : &*found;
}

void DrivesPrivate::end_job(const QString& id) {
    in_work.remove(id);
    left_alone.remove(id);
    erasing.remove(id);
    lost_sight_of.remove(id);
    // Not asked meanwhile.
    ask_space(id);
}

void DrivesPrivate::start_job(const QString& id, FailSignal failed, std::function<void()> job) {
    QMetaObject::invokeMethod(
        this,
        [this, id, failed, job = std::move(job)] {
            if (in_work.contains(id)) {
                emit (owner->*failed)(id, DriveError::busy);
                return;
            }
            in_work.insert(id);
            job();
        },
        Qt::QueuedConnection);
}

void DrivesPrivate::fail(const QString& id, FailSignal failed, DriveError error) {
    const bool untouched = (failed == &Drives::prepare_failed || failed == &Drives::rename_failed) &&
                           !erasing.contains(id) &&
                           (error == DriveError::failed || error == DriveError::no_service);
    end_job(id);
    emit (owner->*failed)(id, untouched ? DriveError::untouched : error);
}

void DrivesPrivate::fail_after_read(const QString& id, FailSignal failed, DriveError error) {
    read([this, id, failed, error](bool /*fresh*/) {
        fail(id, failed, is_gone(id) ? DriveError::gone : error);
    });
}

QVariantMap DrivesPrivate::options() const {
    return sources.may_ask ? QVariantMap{} : QVariantMap{{u"auth.no_user_interaction"_s, true}};
}

QDBusMessage DrivesPrivate::call_to(const QString& path, const char* interface, const QString& method,
                                    const QVariantList& arguments) const {
    QDBusMessage call = QDBusMessage::createMethodCall(QLatin1StringView(udisks::service), path,
                                                       QLatin1StringView(interface), method);
    call.setInteractiveAuthorizationAllowed(sources.may_ask);
    call.setArguments(arguments.isEmpty() ? QVariantList{options()} : arguments);
    return call;
}

bool DrivesPrivate::is_gone(const QString& id) const {
    return service == DriveService::ready && listed(id) == nullptr && !lost_sight_of.contains(id);
}

DriveError DrivesPrivate::gone_or_no_service(const QString& id) const {
    return is_gone(id) ? DriveError::gone : DriveError::no_service;
}

void DrivesPrivate::with_drive(const QString& id, FailSignal failed, FoundJob job) {
    read([this, id, failed, job = std::move(job)](bool fresh) {
        if (!fresh) {
            fail(id, failed, DriveError::no_service);
            return;
        }
        const auto found = std::ranges::find(last_found, id, [](const FoundDrive& each) { return each.drive.id; });
        if (found == last_found.end()) {
            fail(id, failed, gone_or_no_service(id));
            return;
        }
        job(*found);
    });
}

void DrivesPrivate::mount(const QString& id) {
    start_job(id, &Drives::mount_failed, [this, id] {
        with_drive(id, &Drives::mount_failed, [this](const FoundDrive& found) { mount_found(found); });
    });
}

void DrivesPrivate::mount_found(const FoundDrive& found, MountProgress progress) {
    const QString id = found.drive.id;
    if (found.drive.reason == DriveReason::no_file_system && mount_later(id, progress)) {
        return;
    }
    if (found.drive.state == DriveState::locked) {
        // Refused through read(), as finish_mount does: the window then shows the locked page with the reason of
        // the list as it is shown by then, not of this answer alone.
        read([this, id](bool /*fresh*/) {
            const Drive* drive = listed(id);
            fail(id, &Drives::mount_failed,
                 drive == nullptr ? gone_or_no_service(id)
                                  : drive->state == DriveState::locked ? DriveError::locked : DriveError::failed);
        });
        return;
    }
    if (!found.drive.mount_point.isEmpty()) {
        finish_mounted(id, found.drive.mount_point, progress);
        return;
    }
    if (found.drive.old_mount) {
        close_old_mount(found, progress);
        return;
    }
    const auto answered = [this, id, progress, file_system = found.drive.file_system](const QDBusMessage& answer) {
        if (answer.type() != QDBusMessage::ErrorMessage) {
            finish_mount(id, progress);
            return;
        }
        const QDBusError error(answer);
        read([this, id, progress, error, file_system](bool fresh) {
            if (!fresh) {
                // Not known whether the desktop was faster: a drive that is open must not be called damaged.
                fail(id, &Drives::mount_failed, DriveError::no_service);
                return;
            }
            // The desktop was faster.
            if (const Drive* drive = listed(id); drive != nullptr && !drive->mount_point.isEmpty()) {
                finish_mounted(id, drive->mount_point, progress);
                return;
            }
            const bool may_pass = is_udisks_error(error, "Failed"_L1) || meaning_of(error) == DriveError::gone;
            if (!is_gone(id) && may_pass && mount_later(id, progress)) {
                return;
            }
            const auto why = [&] {
                if (is_gone(id)) {
                    return DriveError::gone;
                }
                if (!is_udisks_error(error, "Failed"_L1)) {
                    return meaning_of(error);
                }
                return lacks_file_system(sources.file_systems, file_system) ? DriveError::no_driver : DriveError::damaged;
            };
            fail(id, &Drives::mount_failed, why());
        });
    };
    send(call_to(found.files_path, udisks::file_system, u"Mount"_s), answered);
}

bool DrivesPrivate::mount_later(const QString& id, MountProgress progress) {
    if (progress.closed == 0 || progress.tried_again >= most_settling_tries) {
        return false;
    }
    ++progress.tried_again;
    QTimer::singleShot(sources.settling, this, [this, id, progress] {
        with_drive(id, &Drives::mount_failed, [this, progress](const FoundDrive& found) { mount_found(found, progress); });
    });
    return true;
}

bool DrivesPrivate::mounts_anew(const QString& id, MountProgress progress) {
    const auto found = std::ranges::find(last_found, id, [](const FoundDrive& each) { return each.drive.id; });
    if (found == last_found.end() || !found->drive.old_mount) {
        return false;
    }
    mount_found(*found, progress);
    return true;
}

void DrivesPrivate::close_old_mount(const FoundDrive& found, MountProgress progress) {
    const QString id = found.drive.id;
    if (progress.closed >= most_rounds) {
        fail(id, &Drives::mount_failed, DriveError::busy);
        return;
    }
    ++progress.closed;
    // Not a thing the user asked for, so it asks him for no password: a mount of another user stays.
    QDBusMessage call = call_to(found.files_path, udisks::file_system, u"Unmount"_s,
                                {QVariantMap{{u"auth.no_user_interaction"_s, true}}});
    call.setInteractiveAuthorizationAllowed(false);
    const bool only_one = found.mount_points.size() == 1;
    leave_alone(id, [this, call, id, progress, only_one, whole_path = found.whole_path] {
        send(call, [this, id, progress, only_one, whole_path](const QDBusMessage& answer) {
            const QDBusError error(answer);
            const bool none_left = is_udisks_error(error, "NotMounted"_L1);
            if (!error.isValid() || none_left) {
                if (only_one || none_left) {
                    // The desktop may have mounted it at the same place by the next reading: that mount is a new one. Of
                    // several, UDisks does not tell which one it closed.
                    seen_mounts.remove(whole_path);
                }
                // Once more when it is mounted at another place too.
                with_drive(id, &Drives::mount_failed,
                           [this, progress](const FoundDrive& now) { mount_found(now, progress); });
                return;
            }
            // Gone may be its partition alone, for a moment, when another program closed the mount first.
            const DriveError why = meaning_of(error);
            const bool may_pass = why == DriveError::busy || why == DriveError::gone;
            if (!may_pass || !mount_later(id, progress)) {
                fail_after_read(id, &Drives::mount_failed, why);
            }
        });
    });
}

void DrivesPrivate::finish_mounted(const QString& id, const QString& mount_point, MountProgress progress) {
    // The answer or the limit, whichever comes first, decides the mount; the other only updates what the limit
    // reported.
    struct Question {
        bool decided = false;
        std::optional<bool> answer;
    };
    const auto question = std::make_shared<Question>();
    const auto answered = [this, id, mount_point, progress, question](std::optional<bool> open) {
        question->answer = open;
        if (std::exchange(question->decided, true)) {
            // The limit reported the mount already: the answer only says whether this user may write there.
            open_answer(id, mount_point, open == true);
            return;
        }
        if (open == true) {
            finish_mount(id, progress);
            return;
        }
        // Read first: a mount whose medium went answers no as well.
        read([this, id, progress, open](bool fresh) {
            if (!fresh || !mounts_anew(id, progress)) {
                fail(id, &Drives::mount_failed, open ? DriveError::other_user : DriveError::failed);
            }
        });
    };
    // The "may this user write there" question goes on a thread of its own; the drive's entry remembers it is out,
    // so that an eject, prepare or rename waits for it as for the free space.
    spaces[id].open_asking = true;
    ask_apart<std::optional<bool>>([ask = sources.open_to_user, mount_point] { return ask(mount_point); },
                                   [this, id, answered](std::optional<std::optional<bool>> open) {
                                       if (const auto space = spaces.find(id); space != spaces.end()) {
                                           space->open_asking = false;
                                       }
                                       answers_came(id);
                                       answered(open.value_or(std::nullopt));
                                   });
    QTimer::singleShot(sources.patience, this, [this, id, mount_point, progress, question] {
        if (std::exchange(question->decided, true)) {
            return;
        }
        // The limit came first: read the list again and report the drive mounted if it is, as read-only comes from
        // mountinfo, which never blocks; only "may this user write" stays unknown until the answer comes.
        read([this, id, mount_point, progress, question](bool fresh) {
            if (!fresh) {
                fail(id, &Drives::mount_failed, DriveError::no_service);
                return;
            }
            if (mounts_anew(id, progress)) {
                return;
            }
            const auto drive = std::ranges::find(drives, id, &Drive::id);
            if (drive == drives.end()) {
                fail(id, &Drives::mount_failed, gone_or_no_service(id));
                return;
            }
            if (drive->mount_point.isEmpty()) {
                fail(id, &Drives::mount_failed, DriveError::failed);
                return;
            }
            bool marked = false;
            if (drive->state != DriveState::locked && question->answer != true && drive->mount_point == mount_point) {
                // Listed read-only until the answer comes, about this mount point.
                open_asked.insert(id, {mount_point, *drive});
                drive->state = DriveState::locked;
                drive->reason = DriveReason::mounted_read_only;
                marked = true;
            }
            end_job(id);
            // A slot of changed() may run an event loop, which replaces the list, or delete the Drives object.
            const QString place = drive->mount_point;
            const QPointer<DrivesPrivate> alive = this;
            if (marked) {
                emit owner->changed();
            }
            if (alive) {
                emit owner->mounted(id, place);
            }
        });
    });
}

// The answer that came after the limit reported the drive mounted: whether this user may write there. Only an
// answer about the mount the limit reported lifts the mark; one about an earlier mount of the same drive does not.
void DrivesPrivate::open_answer(const QString& id, const QString& mount_point, bool open) {
    const auto asked = open_asked.find(id);
    if (asked == open_asked.end() || asked->mount_point != mount_point) {
        return;
    }
    if (!open) {
        // This user may not write there: it stays read-only.
        return;
    }
    const DriveState as_found_state = asked->as_found.state;
    const DriveReason as_found_reason = asked->as_found.reason;
    open_asked.erase(asked);
    const auto drive = std::ranges::find(drives, id, &Drive::id);
    if (drive != drives.end() && (drive->state != as_found_state || drive->reason != as_found_reason)) {
        drive->state = as_found_state;
        drive->reason = as_found_reason;
        emit owner->changed();
    }
}

void DrivesPrivate::finish_mount(const QString& id, MountProgress progress) {
    read([this, id, progress](bool fresh) {
        if (fresh && mounts_anew(id, progress)) {
            return;
        }
        const Drive* drive = listed(id);
        if (!fresh) {
            // The mount point of an old list may be another drive's by now.
            fail(id, &Drives::mount_failed, DriveError::no_service);
        } else if (drive == nullptr) {
            fail(id, &Drives::mount_failed, gone_or_no_service(id));
        } else if (drive->state == DriveState::locked) {
            // Mounted read-only, as the file system is damaged.
            fail(id, &Drives::mount_failed, DriveError::locked);
        } else if (drive->mount_point.isEmpty()) {
            // Unmounted meanwhile: the answer's mount point is gone.
            fail(id, &Drives::mount_failed, DriveError::failed);
        } else {
            end_job(id);
            emit owner->mounted(id, drive->mount_point);
        }
    });
}

void DrivesPrivate::leave_alone(const QString& id, const std::function<void()>& then) {
    left_alone.insert(id);
    // Waits for what is still being asked of the drive: its free space, and whether this user may write there.
    if (const auto space = spaces.find(id); space != spaces.end() && (space->asking || space->open_asking)) {
        const quint64 wait = ++waited[id];
        space->after = then;
        QTimer::singleShot(sources.patience, this, [this, id, wait] {
            // Only the timer of the wait still waiting: an older one must not run a later job's `then`.
            if (waited.value(id) == wait) {
                go_on_without_answers(id);
            }
        });
    } else {
        then();
    }
}

void DrivesPrivate::release(const QString& id, FailSignal failed, const FoundJob& then, int round, bool files_only) {
    with_drive(id, failed, [this, failed, then, round, files_only](const FoundDrive& found) {
        release_found(found, failed, then, round, files_only);
    });
}

void DrivesPrivate::release_found(const FoundDrive& found, FailSignal failed, const FoundJob& then, int round,
                                  bool files_only) {
    const QString id = found.drive.id;
    if (round >= most_rounds) {
        fail(id, failed, DriveError::busy);
        return;
    }
    // One thing at a time, the innermost first, until nothing is left.
    QDBusMessage call;
    if (files_only && !found.mounted_paths.contains(found.files_path)) {
        // Only the part with the files is closed for it; the other parts stay as they are.
        then(found);
        return;
    }
    if (!found.mounted_paths.isEmpty()) {
        call = call_to(files_only ? found.files_path : found.mounted_paths.last(), udisks::file_system, u"Unmount"_s);
    } else if (in_use_by_another_device(found, sources.sys)) {
        // Not a program with windows: the system holds a part of the drive (a volume group or a RAID set), or what
        // an encrypted part holds open. Checked before Lock, so that a LUKS part with LVM inside is told as system
        // use, not as a failed Lock.
        fail(id, failed, DriveError::system_use);
        return;
    } else if (!found.opened_paths.isEmpty()) {
        call = call_to(found.opened_paths.first(), udisks::encrypted, u"Lock"_s);
    } else {
        then(found);
        return;
    }
    send(call, [this, id, failed, then, round, files_only](const QDBusMessage& answer) {
        if (answer.type() != QDBusMessage::ErrorMessage || is_udisks_error(QDBusError(answer), "NotMounted"_L1)) {
            release(id, failed, then, round + 1, files_only);
            return;
        }
        fail_after_read(id, failed, meaning_of(QDBusError(answer)));
    });
}

void DrivesPrivate::eject(const QString& id) {
    start_job(id, &Drives::eject_failed, [this, id] {
        leave_alone(id, [this, id] {
            release(id, &Drives::eject_failed, [this](const FoundDrive& found) { switch_off(found); });
        });
    });
}

void DrivesPrivate::switch_off(const FoundDrive& found) {
    const QString id = found.drive.id;
    if (found.switch_off == SwitchOff::none) {
        finish_eject(id);
        return;
    }
    const bool power_off = found.switch_off == SwitchOff::power_off;
    const QDBusMessage call = call_to(found.drive_path, udisks::drive, power_off ? u"PowerOff"_s : u"Eject"_s);
    send(call, [this, id, power_off](const QDBusMessage& answer) {
        const QDBusError error(answer);
        // All is written already: only a sign that a program still uses the drive makes it unsafe to unplug.
        if (is_udisks_error(error, "DeviceBusy"_L1)) {
            fail(id, &Drives::eject_failed, DriveError::busy);
        } else if (power_off && is_udisks_error(error, "Failed"_L1)) {
            fail(id, &Drives::eject_failed, DriveError::failed);
        } else {
            finish_eject(id);
        }
    });
}

void DrivesPrivate::finish_eject(const QString& id) {
    // Everything is unmounted and the device's answer is in: safe to unplug, also when no fresh list comes.
    read([this, id](bool /*fresh*/) {
        end_job(id);
        emit owner->ejected(id);
    });
}

void DrivesPrivate::prepare(const Drive& seen, const Preparation& preparation) {
    const QString id = seen.id;
    start_job(id, &Drives::prepare_failed, [this, id, seen, preparation] {
        with_drive(id, &Drives::prepare_failed, [this, seen, preparation](const FoundDrive& found) {
            prepare_found(seen, found, preparation);
        });
    });
}

void DrivesPrivate::prepare_found(const Drive& seen, const FoundDrive& found, const Preparation& preparation) {
    const QString id = found.drive.id;
    if (const auto error = objection(seen, found)) {
        fail(id, &Drives::prepare_failed, *error);
        return;
    }
    const QDBusMessage question = call_to(QLatin1StringView(udisks::manager_object), udisks::manager, u"CanFormat"_s,
                                          {QString(type_name(preparation.file_system))});
    send(question, [this, id, seen, preparation](const QDBusMessage& answer) {
        if (answer.type() == QDBusMessage::ErrorMessage) {
            fail(id, &Drives::prepare_failed, meaning_of(QDBusError(answer)));
            return;
        }
        if (!can_format(answer)) {
            fail(id, &Drives::prepare_failed, DriveError::no_tool);
            return;
        }
        leave_alone(id, [this, id, seen, preparation] {
            release(id, &Drives::prepare_failed,
                    [this, seen, preparation](const FoundDrive& found) { erase(seen, found, preparation); });
        });
    });
}

void DrivesPrivate::erase(const Drive& seen, const FoundDrive& found, const Preparation& preparation) {
    const QString id = found.drive.id;
    // Again, right before.
    if (const auto error = objection(seen, found)) {
        fail(id, &Drives::prepare_failed, *error);
        return;
    }
    erasing.insert(id);
    if (found.start_path.isEmpty()) {
        make_table(found, preparation, false);
        return;
    }
    // The new partition starts where this one does, so it would show the old file system until UDisks has wiped it: the
    // desktop opens that at once, and UDisks then fails as the partition is in use.
    const QDBusMessage call = call_to(found.start_path, udisks::block, u"Format"_s, {QString(empty_name), options()});
    send(call, [this, id, preparation, found](const QDBusMessage& answer) {
        const bool wiped = answer.type() != QDBusMessage::ErrorMessage;
        if (!wiped) {
            const DriveError error = meaning_of(QDBusError(answer));
            // One that cannot be wiped is no reason to stop: the new table may still go through.
            if (error != DriveError::failed) {
                fail_after_read(id, &Drives::prepare_failed, error);
                return;
            }
        }
        with_same_medium(found, [this, id, preparation, wiped](const FoundDrive& now) {
            // The wiped one shows none: another card, also where the kernel counts no media.
            if (wiped && !now.start_path.isEmpty()) {
                fail(id, &Drives::prepare_failed, DriveError::gone);
                return;
            }
            make_table(now, preparation, true);
        });
    });
}

void DrivesPrivate::with_same_medium(const FoundDrive& before, FoundJob job) {
    const QString id = before.drive.id;
    with_drive(id, &Drives::prepare_failed,
               [this, id, disk_sequence = before.drive.disk_sequence, job = std::move(job)](const FoundDrive& now) {
                   if (now.drive.disk_sequence != disk_sequence) {
                       fail(id, &Drives::prepare_failed, DriveError::gone);
                       return;
                   }
                   job(now);
               });
}

void DrivesPrivate::make_table(const FoundDrive& found, const Preparation& preparation, bool contents_gone) {
    const QDBusMessage call =
        call_to(found.whole_path, udisks::block, u"Format"_s, {QString(mbr_table_name), options()});
    send(call, [this, preparation, found, contents_gone](const QDBusMessage& answer) {
        if (answer.type() == QDBusMessage::ErrorMessage) {
            const QDBusError error(answer);
            fail_after_read(found.drive.id, &Drives::prepare_failed,
                            contents_gone ? meaning_after_loss(error) : meaning_of(error));
            return;
        }
        with_same_medium(found, [this, preparation](const FoundDrive& now) { make_partition(now, preparation); });
    });
}

void DrivesPrivate::make_partition(const FoundDrive& found, const Preparation& preparation) {
    const PreparedPartition partition = prepared_partition(found.drive.size, preparation.file_system);
    QVariantMap file_system_options = options();
    if (!preparation.label.isEmpty()) {
        file_system_options.insert(u"label"_s, preparation.label);
    }
    const QDBusMessage call =
        call_to(found.whole_path, udisks::partition_table, u"CreatePartitionAndFormat"_s,
                {QVariant::fromValue(static_cast<quint64>(partition.start)),
                 QVariant::fromValue(static_cast<quint64>(partition.size)), partition.type, QString(), options(),
                 QString(type_name(preparation.file_system)), file_system_options});
    send(call, [this, id = found.drive.id](const QDBusMessage& answer) {
        if (answer.type() != QDBusMessage::ErrorMessage) {
            finish_changed(id, &Drives::prepare_failed, &Drives::prepared);
            return;
        }
        fail_after_read(id, &Drives::prepare_failed, meaning_after_loss(QDBusError(answer)));
    });
}

void DrivesPrivate::finish_changed(const QString& id, FailSignal failed, DoneSignal done) {
    // Done also when no fresh list comes, as UDisks has answered the change.
    read([this, id, failed, done](bool /*fresh*/) {
        if (listed(id) == nullptr) {
            fail(id, failed, gone_or_no_service(id));
            return;
        }
        end_job(id);
        emit (owner->*done)(id);
    });
}

void DrivesPrivate::rename(const Drive& seen, const QString& label) {
    const QString id = seen.id;
    start_job(id, &Drives::rename_failed, [this, id, seen, label] {
        with_drive(id, &Drives::rename_failed,
                   [this, seen, label](const FoundDrive& found) { rename_found(seen, found, label); });
    });
}

void DrivesPrivate::rename_found(const Drive& seen, const FoundDrive& found, const QString& label) {
    const QString id = found.drive.id;
    if (const auto error = rename_refusal(seen, found, label)) {
        fail(id, &Drives::rename_failed, *error);
        return;
    }
    leave_alone(id, [this, id, seen, label] {
        release(id, &Drives::rename_failed,
                [this, seen, label](const FoundDrive& unmounted) { set_label(seen, unmounted, label); }, 0, true);
    });
}

void DrivesPrivate::set_label(const Drive& seen, const FoundDrive& found, const QString& label) {
    const QString id = found.drive.id;
    // Again, right before: unmounting may have shown what mounting hid.
    if (const auto error = rename_refusal(seen, found, label)) {
        fail(id, &Drives::rename_failed, *error);
        return;
    }
    erasing.insert(id);
    send(call_to(found.files_path, udisks::file_system, u"SetLabel"_s, {label, options()}),
         [this, id](const QDBusMessage& answer) {
             if (answer.type() == QDBusMessage::ErrorMessage) {
                 fail_after_read(id, &Drives::rename_failed, meaning_of(QDBusError(answer)));
                 return;
             }
             finish_changed(id, &Drives::rename_failed, &Drives::renamed);
         });
}

Drives::Drives(QObject* parent) : Drives(DriveSources{}, parent) {}

Drives::Drives(DriveSources sources, QObject* parent)
    : DriveSource(parent), d(std::make_unique<DrivesPrivate>(std::move(sources), this)) {}

Drives::~Drives() = default;

QList<Drive> Drives::list() const {
    return d->list();
}

std::optional<DriveDetails> Drives::details(const QString& id) const {
    return d->details(id);
}

DriveService Drives::service() const {
    return d->state();
}

void Drives::refresh() {
    d->read();
}

void Drives::mount(const QString& id) {
    d->mount(id);
}

void Drives::eject(const QString& id) {
    d->eject(id);
}

void Drives::prepare(const Drive& seen, const Preparation& preparation) {
    d->prepare(seen, preparation);
}

void Drives::rename(const Drive& seen, const QString& label) {
    d->rename(seen, label);
}

} // namespace tidystick

#include "drives.moc"
