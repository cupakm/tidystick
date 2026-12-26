#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks the checks behind the manual's Privacy section. The source checks of tests/privacy_sources_check.py on a copy
of the sources with a breach planted in MainWindow::eject(); privacy_check.py's judging of a trace on made-up lines and its report of a session that does not end;
and the package and manual checks on stand-in trees: a maintainer script in
the program's packages fails no_background_job, Arch's install script of the repository
passes unless it fetches or starts something, a scheduled job anywhere fails (by its text or its file's name); a source that
does not require the signature, or takes that back, one that is no package file, an Arch install script that leaves the
section behind and a key other than the repository's fail package_adds_the_signed_repository; an address on the internet
or from the root in a manual page or its stylesheet, in whatever tag, fails manual_loads_nothing_online; a statement of
the Privacy section without its test, or in one language only, fails the check of the manual. Sources only: ctest
privacy_sources_test."""
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import privacy_check as traced
import privacy_sources_check as check

# A maintainer script's line, as Arch's install file has it.
SCRIPT_LINE = "post_install() {\n"
TIMER_LINE = "OnCalendar=daily\n"
REAL_ROOT = Path(__file__).resolve().parent.parent
# The program's package sources, each requiring the signature.
SIGNED_SOURCES = {
    check.SOURCES / "tidystick.sources.in": "Types: deb\nSigned-By: @KEYRING@\n",
    check.SOURCES / "tidystick.repo.in": "[tidystick]\ngpgcheck=1\nrepo_gpgcheck=1\n",
    check.ARCH_INSTALL: ("post_install() {\n    printf 'SigLevel = Required DatabaseRequired\\n'\n}\npre_remove() {\n"
                         "    sed -i '/x/d' /etc/pacman.conf\n}\n"),
}
PACKAGING_LINES = ("install(FILES x DESTINATION /etc/apt/sources.list.d)\ninstall(FILES y DESTINATION /etc/yum.repos.d)\n"
                   "install(FILES z DESTINATION /etc/pacman.d)\n"
                   'set(CPACK_RPM_USER_FILELIST "%config(noreplace) /etc/yum.repos.d/tidystick.repo")\n')
# The line of a file that a test's line added behind them is on.
ADDED_LINE = PACKAGING_LINES.count("\n") + 1
OTHER_FINGERPRINT = "0000 1111 2222 3333 4444 5555 6666 7777 8888 9999"
PAGE = ('<html><head><link rel="stylesheet" href="../style.css"></head><body><a href="#keys">Keys</a>'
        '<img src="../images/a.webp" srcset="../images/a.webp 1x"></body></html>\n')


# The function the breaches are planted in, at its start.
PLANTED_IN = "void MainWindow::eject() {\n"
PLANTED_FILE = "app/main_window.cpp"


class SourceChecksTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.work.cleanup)
        cls.root = Path(cls.work.name)
        for folder in (*check.CODE_FOLDERS, "cmake"):
            shutil.copytree(REAL_ROOT / folder, cls.root / folder)
        shutil.copy(REAL_ROOT / "CMakeLists.txt", cls.root)

    def change(self, name, edit):
        """Puts edit(text) in the place of a file's text for the rest of the test."""
        path = self.root / name
        text = path.read_text()
        self.addCleanup(path.write_text, text)
        path.write_text(edit(text))

    def planted(self, line, name=PLANTED_FILE, place=PLANTED_IN):
        """The faults with `line` put at the start of MainWindow::eject(), or behind `place` of the file `name`."""
        path = self.root / name
        text = path.read_text()
        self.assertEqual(text.count(place), 1)
        path.write_text(text.replace(place, f"{place}    {line}\n"))
        try:
            return check.faults(self.root)
        finally:
            path.write_text(text)

    def assert_each_fails(self, statement, *lines):
        for line in lines:
            with self.subTest(line=line):
                self.assert_faults_of(self.planted(line), statement)

    def assert_faults_of(self, faults, statement):
        self.assertEqual({fault.split(":", 1)[0] for fault in faults}, {statement}, faults)

    def test_the_sources_pass(self):
        self.assertEqual(check.faults(self.root), [])

    def test_a_setting_by_a_constant_of_another_name_fails(self):
        self.assert_faults_of(self.planted('constexpr QLatin1StringView last_drive("drives/last"); '
                                           "QSettings().setValue(last_drive, m_drive.label);"), "settings_keys")

    def test_a_setting_typed_in_place_on_an_object_of_any_name_fails(self):
        self.assert_faults_of(self.planted('QSettings file; file.setValue(QStringLiteral("drives/last"), m_drive.label);'),
                              "settings_keys")

    def test_a_known_constant_s_name_with_another_key_fails(self):
        self.assert_faults_of(self.planted('constexpr QLatin1StringView geometry_key("drives/last"); '
                                           "QSettings().setValue(geometry_key, m_drive.label);"), "settings_keys")

    def test_a_settings_object_handed_on_fails(self):
        self.assert_faults_of(self.planted("QSettings file; keep(file);"), "settings_keys")

    def test_a_log_written_by_qfile_fails(self):
        self.assert_faults_of(self.planted('QFile log(QDir::homePath() + "/tidystick.log"); '
                                           "log.open(QIODevice::Append);"), "no_log_file")

    def test_a_setting_through_a_member_fails(self):
        self.assert_faults_of(self.planted('struct { QSettings kept_settings; } store; store.kept_settings.setValue("drives/last", 1);'),
                              "settings_keys")

    def test_a_file_copied_by_qfile_fails(self):
        self.assert_faults_of(self.planted("QFile(m_drive.mount_point).copy(QDir::homePath());"), "no_log_file")

    def test_a_named_file_moved_fails(self):
        self.assert_faults_of(self.planted("QFile kept(m_drive.label); kept.rename(QDir::homePath());"), "no_log_file")

    def test_a_folder_made_fails(self):
        self.assert_faults_of(self.planted("QDir().mkpath(QDir::homePath() + m_drive.label);"), "no_log_file")

    def test_a_move_by_the_standard_library_fails(self):
        self.assert_faults_of(self.planted("std::rename(from, to);"), "no_log_file")

    def test_a_file_moved_through_a_pointer_fails(self):
        self.assert_faults_of(self.planted("auto* kept = new QFile(m_drive.label); kept->rename(to);"), "no_log_file")

    def test_a_copy_wrapped_over_two_lines_fails(self):
        self.assert_faults_of(self.planted("QFile(m_drive.mount_point)\n        .copy(to);"), "no_log_file")

    def test_a_file_declared_in_a_header_and_moved_in_its_source_fails(self):
        self.change("app/main_window.h", lambda text: text + "QFile m_kept_file;\n")
        self.assert_faults_of(self.planted("m_kept_file.rename(to);"), "no_log_file")

    def test_a_log_in_a_source_that_makes_folders_fails(self):
        self.change("core/audio_conversion.cpp", lambda text: text + "void keep(QFile& log) { log.open(QIODevice::Append); }\n")
        self.assert_faults_of(check.faults(self.root), "no_log_file")

    def test_a_move_by_qdir_and_a_temporary_folder_fail(self):
        self.assert_each_fails("no_log_file", "QDir().rename(from, to);", "QTemporaryDir kept(to);")

    def test_a_file_deleted_cut_or_changed_fails(self):
        self.assert_each_fails(
            "no_log_file", "fs::remove(song);", "std::filesystem::remove_all(song);", "fs::resize_file(song, 0);",
            "fs::last_write_time(song, now);", "fs::permissions(song, rights);", "::unlink(song);", "unlink(song);",
            "if (gone) unlink(song);", "return ::truncate(song, 0);", "::chmod(song, 0);", "::setxattr(song, name, value, 1, 0);",
            "utimensat(AT_FDCWD, song, times, 0);", "futimens(file, times);", "std::remove(song);", "remove(song);",
            "QFile::remove(song);", "QFile(song).resize(0);", "QFile song_file(name); song_file.remove();",
            "QFile::setPermissions(song, rights);", "QDir(folder).removeRecursively();", "QDir().rmdir(folder);")

    def test_a_picture_saved_fails(self):
        self.assert_each_fails("no_log_file", "QImage().save(QDir::homePath() + m_drive.label);", "grab().save(to);",
                               "picture->save(to);", "QImageWriter writer(to);")

    def test_a_file_moved_by_a_name_found_by_its_arguments_fails(self):
        self.assert_each_fails("no_log_file", "rename(from, to);", "copy_file(from, to);", "const bool moved = copy_file(from, to);",
                               "return rename(from, to);", "create_directories(to);")

    def test_the_file_system_by_another_name_fails(self):
        self.assert_each_fails("no_log_file", "namespace files = std::filesystem;", "using namespace std::filesystem;",
                               "using fs::copy_file;", "using namespace fs;")

    def test_a_declaration_by_such_a_name_passes(self):
        self.assertEqual(self.planted("struct { void rename(int entry); bool truncate(int size); QString& remove(int at); } kept;"), [])

    def test_a_call_in_a_file_with_a_function_of_that_name_fails(self):
        for name, line in (("core/audio_tags.cpp", "truncate(song, 0);"), ("app/drive_model.cpp", "rename(from, to);"),
                           ("core/write_drive.cpp", "copy(from, to);"), ("drives/drives.cpp", "rename(from, to);")):
            with self.subTest(name=name):
                self.change(name, lambda text, line=line: f"{text}void keep() {{ {line} }}\n")
                self.assert_faults_of(check.faults(self.root), "no_log_file")
                self.doCleanups()

    def test_a_log_by_another_stream_or_mode_fails(self):
        self.assert_each_fails("no_log_file", "std::basic_ofstream<char> log(to);", "std::wofstream log(to);", "std::fstream log(to);",
                               "using enum QIODeviceBase::OpenModeFlag; file.open(Append);",
                               "file.open(QIODevice::OpenMode(4));", "::open(to, O_APPEND);", "syscall(SYS_openat, at, to, 1);")

    def test_a_file_deleted_in_a_source_that_writes_otherwise_fails(self):
        self.change("app/audio_preview.cpp", lambda text: text + "void drop() { fs::remove(m_source); }\n")
        self.assert_faults_of(check.faults(self.root), "no_log_file")

    def test_a_listed_way_of_writing_that_is_gone_fails(self):
        self.change("core/pull_safe.cpp", lambda text: text.replace("unlink(path.c_str())", "keep(path)"))
        self.assertEqual(check.faults(self.root), ["no_log_file: core/pull_safe.cpp is listed as writing by unlink( and does not"])

    def test_a_connection_fails(self):
        self.assert_each_fails(
            "no_network_code", "#include <QNetworkAccessManager>", "#include <QTcpSocket>", "#include <QLocalSocket>",
            "QLocalSocket desktop;", "#include <sys/socket.h>", "const int out = ::socket(AF_INET, SOCK_STREAM, 0);",
            'QDBusInterface("org.freedesktop.portal.Desktop", path, name).call("Open", m_drive.label);',
            'portal.call("OpenURI", m_drive.label);', "QDBusConnection::sessionBus().send(message);")

    def test_a_network_library_asked_of_cmake_fails(self):
        components = "COMPONENTS Core DBus Widgets LinguistTools Multimedia)"
        for wanted, line in (
                (components.replace(")", " Network)"), ""), (components.replace(")", "\n    Network)"), ""),
                (components, "target_link_libraries(tidystick PRIVATE Qt6::Network)"),
                (components, "target_link_libraries(tidystick PRIVATE\n    Qt::Network)"),
                (components, "find_package(CURL REQUIRED)"), (components, "find_package(Qt6WebSockets REQUIRED)")):
            with self.subTest(wanted=wanted, line=line):
                path = self.root / "CMakeLists.txt"
                text = path.read_text()
                self.assertEqual(text.count(components), 1)
                path.write_text(text.replace(components, wanted) + line + "\n")
                try:
                    self.assert_faults_of(check.faults(self.root), "no_network_code")
                finally:
                    path.write_text(text)

    def test_an_address_other_than_the_website_s_fails(self):
        self.assert_each_fails("opens_only_on_a_click", 'const char* updates = "https://example.org/latest";',
                               "QDesktopServices::openUrl(page);")

    def test_a_player_s_source_that_is_no_local_file_fails(self):
        self.assert_each_fails("local_files_only", "QMediaPlayer player; player.setSource(QUrl(m_drive.label));",
                               "player->setSource(\n        QUrl(m_drive.label));", "player.setSourceDevice(device);",
                               "player.setSourceDevice(m_file, QUrl(m_drive.label));",
                               "const auto set = &QMediaPlayer::setSource;")

    def test_a_player_whose_source_is_never_set_fails(self):
        self.change("app/audio_preview.cpp", lambda text: text.replace("setSource", "openSource"))
        self.assert_faults_of(check.faults(self.root), "local_files_only")

    def test_a_player_whose_device_is_no_local_file_fails(self):
        self.change("app/audio_preview.h", lambda text: text.replace("PreviewFile* m_file", "QIODevice* m_file"))
        self.assert_faults_of(check.faults(self.root), "local_files_only")

    def test_a_program_started_fails(self):
        self.assert_faults_of(self.planted('QProcess::startDetached("curl", {m_drive.label});'), "no_network_code")


class TraceJudgingTest(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory()
        self.root = Path(self.work.name).resolve()
        self.sound = self.root / "sound"

    def tearDown(self):
        self.work.cleanup()

    def judged(self, *lines):
        return traced.judge([f"100 {line}" for line in lines], self.root, self.root / "stick", self.sound)

    def connect(self, path, result="0"):
        return f'connect(5<socket:[1]>, {{sa_family=AF_UNIX, sun_path="{path}"}}, 110) = {result}'

    def opened(self, path):
        return f'openat(AT_FDCWD<{self.root}/cwd>, "{path}", O_RDONLY|O_CLOEXEC) = 3<{path}>'

    def missed(self, path):
        return f'openat(AT_FDCWD<{self.root}/cwd>, "{path}", O_RDONLY) = -1 ENOENT (No such file or directory)'

    def call(self, name, path, rest):
        """A call that names its file from a folder: openat, mknodat, ..."""
        return f'{name}(AT_FDCWD<{self.root}/cwd>, "{path}", {rest}'

    def test_what_a_session_does_passes(self):
        home = self.root / "home"
        absent = "-1 ENOENT (No such file or directory)"
        self.assertEqual(self.judged(
            self.opened(home / ".config/tidystick/tidystick.conf"), self.opened(home / ".cache/tidystick/write-1-a/0.mp3"),
            self.opened(home / ".config/pulse/cookie"), self.missed(home / ".drirc"), self.connect(self.sound / "pulse/native"),
            self.connect(self.root / "from" / traced.PROBE_SOCKET, absent), self.connect("/var/run/nscd/socket", absent),
            self.opened("/usr/lib/libz.so.1"), self.opened("/proc/self/maps"), self.opened("/dev/urandom"),
            self.call("openat", "/proc/self/fd/23", "O_RDONLY) = 24</memfd:pulseaudio>(deleted)"),
            self.call("openat", "/proc/self/fd/2", "O_RDONLY) = 24<pipe:[123]>"), self.missed("/etc/drirc"), self.opened(self.root / "stick/song.mp3"), self.opened(self.root / "from/added.txt"),
            f"getdents64(5<{self.root}/stick>, 0x1 /* 9 entries */, 32768) = 200",
            "getdents64(5</usr/share/drirc.d>, 0x1 /* 9 entries */, 32768) = 200",
            f"utimensat(21<{self.root}/stick/TIDYSTK.TMP>, NULL, [{{tv_sec=1}}, {{tv_sec=1}}], 0) = 0",
            f"fchmod(44<{home}/.config/tidystick/#51527071>(deleted), 0664) = 0",
            "ftruncate(23</memfd:pulseaudio>(deleted), 67108864) = 0",
            f'chmod("{home}/.config/tidystick/tidystick.conf", 0664) = 0',
            self.call("fchmodat", home / ".cache/tidystick", "0700) = 0"),
            f'setxattr("{self.root}/stick/song.mp3", "user.name", "x", 1, 0) = 0',
        ), [])

    def test_a_folder_with_letters_beyond_ascii_is_read_as_it_is(self):
        line = 'openat(AT_FDCWD</x/cwd>, "/home/x/Projekty-\\304\\215/lib.so", O_RDONLY) = 3</home/x/Projekty-\\304\\215/lib.so>'
        folders = ["/home/x/Projekty-\u010d"]
        self.assertEqual(traced.judge([f"100 {line}"], self.root, self.root / "stick", self.sound, folders), [])

    def test_the_test_s_own_folders_pass(self):
        line = self.opened("/home/someone/build/libtest.so")
        judged = traced.judge([f"100 {line}"], self.root, self.root / "stick", self.sound, ["/home/someone/build"])
        self.assertEqual(judged, [])
        self.assertNotEqual(self.judged(line), [])

    def test_a_file_that_is_none_of_the_session_s_read_fails(self):
        for path in ("/run/media/someone/OTHER/a.mp3", "/home/someone/.mozilla/key4.db", "/dev/sda", "/mnt/disk/a.mp3",
                     "/var/lib/someone/list", self.root / "strace.log"):
            for line in (self.opened(path), self.missed(path)):
                self.assertEqual(self.judged(line),
                                 [f"reads_no_search: a file that is none of the session's or the system's was opened: {path}"])

    def test_a_file_reached_by_a_link_fails(self):
        line = self.call("openat", "/etc/linked", "O_RDONLY) = 3</home/someone/diary.txt>")
        self.assertEqual(self.judged(line), [
            "reads_no_search: a file that is none of the session's or the system's was opened: /home/someone/diary.txt"])

    def test_a_folder_that_is_none_of_the_session_s_listed_fails(self):
        for folder in ("/run/media/someone", "/run/media/someone/OTHER", "/home/someone/Music", "/home", "/", "/dev", "/tmp",
                       self.root, self.root / "home", self.root / "home/.config"):
            line = f"getdents64(5<{folder}>, 0x1 /* 9 entries */, 32768) = 200"
            self.assertEqual(self.judged(line), [f"reads_no_search: {folder} was listed: {line}"])

    def test_a_decoy_looked_at_fails(self):
        for decoy in (self.root / "home" / traced.DECOY_FOLDER, self.root / traced.OTHER_STICK):
            for line in (self.call("newfstatat", decoy, "0x1, 0) = 0"), f'statfs("{decoy}", 0x1) = 0',
                         f'newfstatat(5<{decoy.parent}>, "{decoy.name}/a.mp3", 0x1, 0) = -1 ENOENT (No such file or directory)'):
                self.assertEqual(self.judged(line), [f"reads_no_search: the folder {decoy} was touched: {line}"])

    def test_a_file_outside_made_or_changed_fails(self):
        song = self.root / "from/computer.flac"
        log = "/var/tmp/tidystick.log"
        for path, line in (
                (log, self.call("mknodat", log, "S_IFREG|0600) = 0")), (log, f'mknod("{log}", S_IFREG|0600) = 0'),
                (song, f'chmod("{song}", 0600) = 0'), (song, self.call("fchmodat", song, "0600) = 0")),
                (song, self.call("utimensat", song, "NULL, 0) = 0")), (song, f"utimensat(21<{song}>, NULL, NULL, 0) = 0"),
                (song, f'setxattr("{song}", "user.tidystick", "x", 1, 0) = 0'), (song, f'chown("{song}", 0, 0) = 0'),
                (song, f'fsetxattr(21<{song}>, "user.tidystick", "x", 1, 0) = 0'), (song, f"fchmod(21<{song}>, 0600) = 0"),
                (song, f"ftruncate(21<{song}>, 0) = 0"), (song, f'truncate("{song}", 0) = 0'),
                (song, self.call("openat", song, f"O_WRONLY|O_CLOEXEC) = 3<{song}>")),
                (song, self.call("openat2", song, f"{{flags=O_WRONLY|O_CREAT, mode=0600, resolve=0}}, 24) = 3<{song}>"))):
            with self.subTest(line=line):
                self.assertEqual(self.judged(line), [
                    f"no_other_files: written outside the stick, the settings and the temporary folder: {path}"])

    def test_a_connection_to_the_internet_is_named(self):
        for line in (('connect(5<socket:[1]>, {sa_family=AF_INET6, sin6_port=htons(443), sin6_flowinfo=htonl(0), '
                      'inet_pton(AF_INET6, "2606::1", &sin6_addr), sin6_scope_id=0}, 28) = -1 ENETUNREACH (Network is unreachable)'),
                     'connect(5<socket:[1]>, {sa_family=AF_INET, sin_port=htons(443), sin_addr=inet_addr("192.0.2.1")}, 16) = 0'):
            family = "AF_INET6" if "AF_INET6" in line else "AF_INET"
            self.assertEqual(self.judged(line), [f"no_connection: connect to {family}: {line}",
                                                 f"no_connection: an internet socket or address: {line}"])

    def test_the_session_is_given_nothing_of_the_desktop(self):
        host = {"DISPLAY": ":0", "WAYLAND_DISPLAY": "wayland-0", "XAUTHORITY": "/run/user/1000/xauth", "LSAN_OPTIONS": "x",
                "XDG_DATA_DIRS": "/home/someone/share", "XDG_CONFIG_DIRS": "/home/someone/config", "ASAN_OPTIONS": "a=1"}
        with mock.patch.dict(os.environ, host):
            environment = traced.sandbox_environment(self.root, {})
        self.assertEqual([name for name in traced.HOST_VARIABLES if name in environment], [])
        self.assertNotIn("/home/someone", environment["XDG_DATA_DIRS"] + environment["XDG_CONFIG_DIRS"])
        self.assertEqual(environment["ASAN_OPTIONS"], "a=1:detect_leaks=0")

    def test_a_file_of_the_home_read_fails(self):
        for name in (".mozilla/key4.db", ".cache/other/history", ".config/other.conf"):
            path = self.root / "home" / name
            for line in (self.opened(path), self.missed(path)):
                self.assertEqual(self.judged(line), [f"reads_no_search: a file of the home was opened: {path}"])

    def test_a_local_socket_of_another_fails(self):
        sent = 'sendmsg(5<socket:[1]>, {msg_name={sa_family=AF_UNIX, sun_path="/run/systemd/journal/socket"}}, 0) = 9'
        for line in (self.connect("/run/systemd/resolve/io.systemd.Resolve"), self.connect("/var/run/nscd/socket"), sent):
            self.assertEqual(self.judged(line), [f"no_connection: a local socket that is not the test's: {line}"])


class HungSessionTest(unittest.TestCase):
    def test_a_session_that_does_not_end_is_reported_by_what_it_waits_in(self):
        def asleep(threads):
            # On a loaded computer it is seen in the call a moment before it sleeps.
            told = "".join(threads)
            return "nanosleep" in told and "state S" in told

        with subprocess.Popen(["sleep", str(traced.TIME_LIMIT_SECONDS)], start_new_session=True) as sleeper:
            try:
                deadline = time.monotonic() + traced.KILL_WAIT_SECONDS
                threads = traced.waiting_threads(sleeper.pid)
                while not asleep(threads) and time.monotonic() < deadline:
                    time.sleep(traced.KILL_POLL_SECONDS)
                    threads = traced.waiting_threads(sleeper.pid)
            finally:
                sleeper.kill()
        log = "".join(f"line {number}\n" for number in range(2 * traced.TAIL_LINES))
        report = traced.hung_report(threads, "out", "", log)
        self.assertRegex(report, rf"(?m)^{sleeper.pid}/{sleeper.pid} sleep: state S, in \S+, system call \w*nanosleep$")
        self.assertIn("--- the end of its output ---\nout\n--- the end of its errors ---\n(nothing)", report)
        self.assertTrue(report.endswith(f"line {2 * traced.TAIL_LINES - 1}"))
        self.assertNotIn(f"line {traced.TAIL_LINES - 1}\n", report)


class PackageChecksTest(unittest.TestCase):
    def setUp(self):
        self.work = tempfile.TemporaryDirectory()
        self.root = Path(self.work.name)
        self.write("CMakeLists.txt", "project(tidystick)\n")
        self.write(check.PACKAGING_CMAKE, PACKAGING_LINES)
        self.write("packaging/arch/PKGBUILD.in", f"pkgname=tidystick\n{check.ARCH_INSTALL_LINE}\n")
        for source, text in SIGNED_SOURCES.items():
            self.write(source, text)
        for real in (check.KEY, check.CONFIG):
            self.write(real, (REAL_ROOT / real).read_text())
        self.write("help/en/index.html", PAGE)
        self.write("help/images/a.webp", "")
        self.write("help/style.css", 'a { background: url("data:image/svg+xml,x"); }\n')

    def tearDown(self):
        self.work.cleanup()

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def faults(self):
        return (check.background_job_faults(self.root) + check.package_source_faults(self.root)
                + check.manual_page_faults(self.root))

    def test_the_stand_in_tree_passes(self):
        self.assertEqual(self.faults(), [])

    def test_a_script_in_the_program_s_package_fails(self):
        self.write("packaging/arch/other.install", SCRIPT_LINE)
        self.write(check.PACKAGING_CMAKE, PACKAGING_LINES + "set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA postinst)\n")
        self.assertEqual(check.background_job_faults(self.root), [
            f"no_background_job: cmake/Packaging.cmake:{ADDED_LINE}: set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA postinst)",
            "no_background_job: packaging/arch/other.install:1: post_install() {",
        ])

    def test_a_script_by_any_of_cpack_s_ways_fails(self):
        for line in ("set(CPACK_RPM_POST_TRANS_SCRIPT_FILE x.sh)", "set(CPACK_RPM_PRE_INSTALL_SCRIPT_FILE x.sh)",
                     'set(CPACK_RPM_SPEC_MORE_DEFINE "%post\\necho")', 'set(CPACK_RPM_SPEC_MORE_DEFINE "%posttrans\\necho")',
                     'set(CPACK_RPM_SPEC_MORE_DEFINE "%triggerin -- bash\\necho")'):
            with self.subTest(line=line):
                self.write(check.PACKAGING_CMAKE, f"{PACKAGING_LINES}{line}\n")
                self.assertEqual(self.faults(), [f"no_background_job: cmake/Packaging.cmake:{ADDED_LINE}: {line}"])

    def test_an_install_script_that_starts_or_fetches_something_fails(self):
        script = SIGNED_SOURCES[check.ARCH_INSTALL]
        for line in ("systemctl enable --now tidystick-update", "curl https://example.org/x > /tmp/x", "cat x | sh",
                     'bash -c "$text"', "setsid tidystick-update"):
            with self.subTest(line=line):
                self.write(check.ARCH_INSTALL, f"{script}{line}\n")
                number = script.count("\n") + 1
                self.assertEqual(self.faults(), [f"no_background_job: {check.ARCH_INSTALL}:{number}: {line}"])

    def test_a_scheduled_job_fails_anywhere(self):
        self.write("packaging/repository/tidystick-update.timer", TIMER_LINE)
        self.write("packaging/repository/rules.in", "dh_installsystemd\n")
        self.write(check.SOURCES / "notes.in", "a cron job\n")
        self.assertEqual(self.faults(), [
            "no_background_job: packaging/repository/tidystick-update.timer: a scheduled job's file",
            "no_background_job: packaging/repository/rules.in:1: dh_installsystemd",
            "no_background_job: packaging/sources/notes.in:1: a cron job",
        ])

    def test_a_source_that_does_not_require_the_signature_fails(self):
        name = "package_adds_the_signed_repository: packaging/sources/tidystick"
        for ending, text, faults in (
                (".repo.in", "[tidystick]\ngpgcheck=1\nrepo_gpgcheck=0\n", ["[tidystick] does not switch repo_gpgcheck on"]),
                (".repo.in", "[tidystick]\nrepo_gpgcheck=1\n", ["[tidystick] does not switch gpgcheck on"]),
                (".sources.in", "Types: deb\nSigned-By: x\n\nTypes: deb\nURIs: y\n", ["a source without Signed-By: Types: deb"])):
            with self.subTest(text=text):
                self.write(check.SOURCES / f"tidystick{ending}", text)
                self.assertEqual(self.faults(), [f"{name}{ending}: {fault}" for fault in faults])
                self.write(check.SOURCES / f"tidystick{ending}", SIGNED_SOURCES[check.SOURCES / f"tidystick{ending}"])

    def test_a_source_that_takes_the_signature_back_fails(self):
        for source, added in (
                ("sources/tidystick.sources.in", "Trusted: yes\n"), ("sources/tidystick.sources.in", "Allow-Insecure: yes\n"),
                ("sources/tidystick.repo.in", "gpgcheck=0\n"), ("sources/tidystick.repo.in", "repo_gpgcheck = 0\n"),
                ("sources/tidystick.repo.in", "[other]\nbaseurl=http://example.org\n"),
                ("sources/tidystick.repo.in", "[other]\ngpgcheck=1\n"),
                ("sources/tidystick.install.in", "printf 'SigLevel = Never\\n'\n"),
                ("sources/tidystick.install.in", "printf 'SigLevel = Required DatabaseRequired TrustAll\\n'\n")):
            with self.subTest(source=source, added=added):
                path = self.root / "packaging" / source
                text = path.read_text()
                path.write_text(text + added)
                faults = self.faults()
                path.write_text(text)
                self.assertTrue(faults)
                for fault in faults:
                    self.assertTrue(fault.startswith(f"package_adds_the_signed_repository: packaging/{source}: "), fault)

    def test_a_source_that_is_no_package_file_fails(self):
        self.write(check.PACKAGING_CMAKE, PACKAGING_LINES.replace("DESTINATION /etc/yum.repos.d", "DESTINATION share/tidystick"))
        self.assertEqual(self.faults(), [
            r"package_adds_the_signed_repository: cmake/Packaging.cmake installs no source by DESTINATION /etc/yum\.repos\.d\)",
        ])

    def test_a_dnf_source_that_an_update_would_overwrite_fails(self):
        self.write(check.PACKAGING_CMAKE, PACKAGING_LINES.replace("%config(noreplace)", "%config"))
        self.assertEqual(self.faults(), [
            ("package_adds_the_signed_repository: cmake/Packaging.cmake installs no source by "
             r"%config\(noreplace\) /etc/yum\.repos\.d/tidystick\.repo"),
        ])

    def test_an_arch_removal_that_leaves_the_section_fails(self):
        text = SIGNED_SOURCES[check.ARCH_INSTALL]
        self.write(check.ARCH_INSTALL, text[:text.index("pre_remove")])
        self.assertEqual(self.faults(), [
            r"package_adds_the_signed_repository: packaging/sources/tidystick.install.in lacks ^pre_remove\(\) \{$",
            (r"package_adds_the_signed_repository: packaging/sources/tidystick.install.in lacks sed -i "
             r".*\[tidystick\].*/etc/pacman\.conf|/etc/pacman\.conf$"),
        ])

    def test_a_key_other_than_the_repository_s_fails(self):
        config = self.root / check.CONFIG
        real = config.read_text()
        wanted = real.split('key_fingerprint = "', 1)[1].split('"', 1)[0]
        config.write_text(real.replace(wanted, OTHER_FINGERPRINT))
        held = wanted.replace(" ", "")
        self.assertEqual(self.faults(), [
            (f"package_adds_the_signed_repository: packaging/sources/tidystick.asc is the key {held}, not the "
             "repository's of packaging/repository/repository.toml"),
        ])

    def test_an_address_on_the_internet_fails(self):
        self.write("help/en/index.html", PAGE.replace("#keys", "https://example.org/").replace(
            "../images/a.webp 1x", "/images/a.webp 1x"))
        self.write("help/style.css", "@import url(https://example.org/a.css);\n")
        self.assertEqual(check.manual_page_faults(self.root), [
            "manual_loads_nothing_online: help/en/index.html:1: https://example.org/",
            "manual_loads_nothing_online: help/en/index.html:1: /images/a.webp",
            "manual_loads_nothing_online: help/style.css:1: @import url(https://example.org/a.css);",
        ])

    def test_an_address_in_other_quotes_or_a_style_fails(self):
        self.write("help/sk/index.html", "<img src='https://example.org/a.png' alt=x>\n<a href=https://example.org/>x</a>\n"
                   '<p style="background: url(https://example.org/b.png)">x</p>\n<style>p {}</style>\n<code>style = dark, src=x</code>\n<p\nstyle="color: red">x</p>\n')
        self.assertEqual(check.manual_page_faults(self.root), [
            "manual_loads_nothing_online: help/sk/index.html:1: https://example.org/a.png",
            "manual_loads_nothing_online: help/sk/index.html:2: https://example.org/",
            "manual_loads_nothing_online: help/sk/index.html:3: an attribute the manual does not use: style",
            "manual_loads_nothing_online: help/sk/index.html:4: <style>",
            "manual_loads_nothing_online: help/sk/index.html:6: an attribute the manual does not use: style",
        ])

    def test_an_address_in_any_tag_fails(self):
        address = "https://example.org/a"
        for tag, fault in (
                (f'<img alt="Help > Manual" src="{address}">', address), (f'<img alt="x"src="{address}">', address),
                (f"<IMG SRC={address}>", address), ('<img src="&#104;ttps://example.org/a">', address),
                (r'<img src="\\example.org\a">', r"\\example.org\a"), (f'<object data="{address}"></object>', "<object>"),
                (f'<embed src="{address}">', "<embed>"), (f'<base href="{address}">', "<base>"),
                (f'<video poster="{address}"></video>', "an attribute the manual does not use: poster"),
                (f'<form action="{address}"></form>', "an attribute the manual does not use: action"),
                (f'<meta http-equiv="refresh" content="0;url={address}">', "an attribute the manual does not use: http-equiv"),
                (f'<svg><image xlink:href="{address}"/></svg>', "an attribute the manual does not use: xlink:href"),
                ("<p onclick=\"fetch('x')\">x</p>", "an attribute the manual does not use: onclick")):
            with self.subTest(tag=tag):
                self.write("help/de/index.html", f"{tag}\n")
                self.assertIn(f"manual_loads_nothing_online: help/de/index.html:1: {fault}", check.manual_page_faults(self.root))

    def test_an_address_in_the_stylesheet_fails(self):
        drawn = 'a { background: url("data:image/svg+xml,http://www.w3.org/2000/svg"); }\n/* https://example.org */\n'
        self.write("help/style.css", drawn)
        self.assertEqual(check.manual_page_faults(self.root), [])
        for rule in ('a { background: image-set("https://example.org/a.png" 1x); }', '@import "https://example.org/a.css";',
                     "a { background: url(//example.org/a.png); }", 'a { background: url(\n"https://example.org/a.png"); }',
                     r'@\69mport "a.css";', 'a { background: url("a.png"); }'):
            with self.subTest(rule=rule):
                self.write("help/style.css", f"{drawn}{rule}\n")
                faults = check.manual_page_faults(self.root)
                self.assertTrue(faults)
                for fault in faults:
                    self.assertRegex(fault, r"^manual_loads_nothing_online: help/style\.css:[34]: ")


class ManualChecksTest(unittest.TestCase):
    # The first statement of each language's section.
    FIRST = '<h2 id="privacy">'
    STATEMENT = "<li>It keeps your settings in the cloud for your comfort.</li>\n"

    @classmethod
    def setUpClass(cls):
        cls.work = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.work.cleanup)
        cls.root = Path(cls.work.name)
        shutil.copytree(REAL_ROOT / "tests", cls.root / "tests", ignore=shutil.ignore_patterns("audio", "__pycache__"))
        for language in ("en", "sk", "de"):
            (cls.root / "help" / language).mkdir(parents=True)

    def setUp(self):
        for language in ("en", "sk", "de"):
            shutil.copy(REAL_ROOT / f"help/{language}/index.html", self.root / f"help/{language}")

    def edit(self, language, old, new):
        """Replaces the first `old` of the language's Privacy section."""
        page = self.root / f"help/{language}/index.html"
        before, section = page.read_text().split(self.FIRST, 1)
        self.assertIn(old, section)
        page.write_text(before + self.FIRST + section.replace(old, new, 1))

    def test_the_manual_passes(self):
        self.assertEqual(check.manual_faults(self.root), [])

    def test_a_statement_without_its_test_fails(self):
        more = check.MANUAL_ITEMS_OF_PRIVACY + 1
        self.edit("en", "<li>", f"{self.STATEMENT}<li>")
        self.assertEqual(check.manual_faults(self.root), [
            f"manual: a statement without its test, or with more than one comment: {self.STATEMENT.removeprefix('<li>').strip()}",
            f"manual: help/en/index.html has {more} privacy statements, {check.MANUAL_ITEMS_OF_PRIVACY} expected",
        ])

    def test_a_statement_with_its_test_in_one_language_only_fails(self):
        more = check.MANUAL_ITEMS_OF_PRIVACY + 1
        cited = self.STATEMENT.replace("</li>", " <!-- test: privacy_check.py:no_connection --></li>")
        for language, statement in (("en", cited), ("sk", self.STATEMENT), ("de", self.STATEMENT)):
            with self.subTest(language=language):
                self.setUp()
                self.edit(language, "<li>", f"{statement}<li>")
                self.assertEqual(check.manual_faults(self.root), [
                    f"manual: help/{language}/index.html has {more} privacy statements, {check.MANUAL_ITEMS_OF_PRIVACY} expected"])

    def test_a_cited_test_that_is_not_there_fails(self):
        self.edit("en", "privacy_check.py:no_connection", "privacy_check.py:no_such_check")
        self.assertEqual(check.manual_faults(self.root), ["manual: cited test not found: privacy_check.py:no_such_check"])


if __name__ == "__main__":
    unittest.main()
