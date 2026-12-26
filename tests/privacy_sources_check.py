# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks of the sources behind the manual's Privacy section, the ones a run cannot show (tests/privacy_check.py
shows what a session does): the program has no network code, no log file and no setting beyond the keys the manual
names, it hands the browser only the website's addresses (Help > Manual, Help > Website, the About box's link) and
the audio player only local files, it writes, changes and deletes files and starts programs only where the lists below
say, its packages add no background job, the program's package adds the signed repository with its key as package files
and nothing that runs by itself, and the manual's source pages, which the website shows, name nothing on other servers.

Each check names the manual statement it backs: no_network_code, no_log_file, settings_keys, opens_only_on_a_click,
local_files_only, no_background_job, package_adds_the_signed_repository, manual_loads_nothing_online. `manual` is the
manual's Privacy section itself: every statement names its test, and every language has the same number of them.
tests/privacy_sources_test.py checks the source checks on a copy of the sources with breaches planted, the package
and page checks on stand-in trees."""
import base64
import binascii
import configparser
import functools
import hashlib
import re
import sys
from dataclasses import dataclass, field
from html.parser import HTMLParser
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CODE_FOLDERS = ("app", "core", "drives")
CODE_SUFFIXES = {".cpp", ".h"}
# Names that mean a connection of the program's own (Qt Network, the C sockets, an HTTP library, a web view), or one that
# another program makes for it: the session's bus, where the desktop's portal opens an address (the program speaks to
# UDisks alone, on the system's bus).
NETWORK_CODE = re.compile(
    r"QtNetwork|<QNetwork|QTcpSocket|QUdpSocket|QSslSocket|QAbstractSocket|QLocalSocket|QLocalServer|QHostInfo|QWebSocket|"
    r"QWebEngine|QWebView|<sys/socket\.h>|<netdb\.h>|<arpa/inet\.h>|getaddrinfo|AF_INET|curl_|libcurl|libsoup|\bsocket\(|"
    r"\bsessionBus\b|\bSessionBus\b|\bconnectToBus\b|freedesktop\.portal|\bOpenURI\b"
)
# Names that mean a log file, a crash or usage report, or a journal (the header <fstream> brings the reading ones too).
LOG_FILE_CODE = re.compile(
    r"qInstallMessageHandler|\bsyslog\b|sd_journal|(?<!<)\b(?:basic_|w)?(?:ofstream|fstream|filebuf)\b|\bfreopen\(|QSaveFile|"
    r"\bfopen\(|breakpad|crashpad|sentry|telemetry|analytics"
)
# The standard library's functions that make, move, change or delete a file or folder.
FILE_FUNCTIONS = ("copy", "copy_file", "copy_symlink", "rename", "create_directory", "create_directories", "create_symlink",
                  "create_directory_symlink", "create_hard_link", "remove", "remove_all", "resize_file", "last_write_time",
                  "permissions")
# Names that mean a file or folder written, copied, moved, made, changed or deleted. A save( writes a file, a picture's
# or a tagged song's.
WRITE_CODE = re.compile(
    r"::(?:WriteOnly|ReadWrite|Append|NewOnly|Truncate)\b|\bOpenMode(?:Flag)?\b|"
    r"\b(?:QTemporaryFile|QTemporaryDir|QLockFile|QImageWriter|QPdfWriter|QPrinter)\b|"
    r"\bO_(?:WRONLY|RDWR|CREAT|TRUNC|APPEND|TMPFILE)\b|\bcreat\(|\bsyscall\(|"
    r"\bQFile::(?:copy|rename|link|moveToTrash|remove|resize|setPermissions)\(|"
    r"\bQFile\([^;]*?\)\s*\.\s*(?:copy|rename|link|moveToTrash|remove|resize|setPermissions)\(|"
    r"\bQDir\([^;]*?\)\s*\.\s*(?:rename|remove|rmdir|rmpath)\(|"
    r"(?:\.|->)\s*(?:mkpath|mkdir|removeRecursively|setFileTime|save)\(|"
    rf"\b(?:fs|std::filesystem)::(?:{'|'.join(FILE_FUNCTIONS)})\b|"
    r"\bstd::(?:rename|remove)\(|\brenameat2?\(|\bmk(?:dtemp|stemp|nod|nodat)\("
)
# std::filesystem under another name than fs, or its names brought in without one, would hide the calls above.
FILE_SYSTEM_NAMES = re.compile(
    r"\bnamespace\s+(?!fs\b)\w+\s*=\s*(?:std::)?filesystem\b|\busing\s+(?:namespace\s+)?(?:std::filesystem|fs)\b[^;=]*;")
# The same functions named alone (found by their arguments, or the C library's), and the system calls that make, move,
# change or delete a file.
PLAIN_CALL = re.compile(
    rf"(?<![\w:.>])(?:::)?(?P<name>{'|'.join(FILE_FUNCTIONS)}|mkdir|mkdirat|symlink|symlinkat|link|linkat|unlink|unlinkat|rmdir|"
    r"truncate|ftruncate|chmod|fchmod|fchmodat|chown|fchown|lchown|fchownat|utime|utimes|utimensat|futimens|futimes|"
    r"[lf]?setxattr|[lf]?removexattr)\(")
# Calls of a class's own function by one of those names, inside the class, each by its beginning: they touch no file (a
# row of the list renamed) or are the write's own, whose ways WRITERS lists.
OWN_CALLS = {
    "app/drive_model.cpp": ("rename(entry_of(index), ",),
    "core/write_drive.cpp": ("copy(entry);",),
}
# What stands before a function's name where it is declared: a word (its type), which is none of these.
LAST_WORD = re.compile(r"(\w+)[>*&]*\s+$")
WORDS_BEFORE_A_CALL = {"return", "else", "do", "co_return", "co_await", "co_yield", "throw", "case", "and", "or", "not"}
# A QFile or QDir under a name (a value, pointer or reference, in whatever source), and a call on it that copies, moves,
# changes or deletes a file (the list's own rename() is no such call).
FILE_VARIABLE = re.compile(
    r"\b(?:QFile|QDir)\b(?:\s*>)?\s*[*&]*\s*(\w+)\s*[({;=,)]|\b(\w+)\s*=\s*(?:new\s+)?(?:QFile|QDir)\b|"
    r"<\s*(?:QFile|QDir)\s*>\s*\(?\s*(\w+)")
FILE_MOVE = (r"\b(?:{names})\s*(?:\.|->)\s*"
             r"(?:copy|rename|link|moveToTrash|remove|resize|setPermissions|rmdir|rmpath)\(")
# A stream into bytes in memory is no file (the list's drag and drop).
MEMORY_STREAM = re.compile(r"\bQDataStream\s+\w+\(&")
# The only files that may write, change or delete a file, each with the kinds it does: the preview's capture of what the
# multimedia libraries print (a temporary file), the conversion folder (what ffmpeg converts it writes itself, into that
# folder; behind a copy that failed there some bytes are tried, then it is removed) and the tags of the copies in it, and
# the write's moves, copies and deletions on the stick, its own folders' among them. A new file or kind here is a new
# place or way the program writes: the manual's statements first.
WRITERS = {
    "app/audio_preview.cpp": {"QTemporaryFile"},
    "core/audio_conversion.cpp": {"O_APPEND", "O_CREAT", "O_WRONLY", "fs::create_directories", "fs::permissions", "fs::remove",
                                  "fs::remove_all", "mkdtemp(", "utimensat("},
    "core/audio_tags.cpp": {"save("},
    "core/copy_folders.cpp": {"O_CREAT", "O_WRONLY", "utimensat("},
    "core/pull_safe.cpp": {"mkdir(", "rmdir(", "unlink("},
    "core/set_order.cpp": {"fs::create_directory", "fs::remove", "renameat2(", "rmdir("},
    "core/write_drive.cpp": {"O_CREAT", "O_WRONLY", "fs::remove_all", "futimens("},
}
# Names that mean another program started, and the only file that may hold one (ffmpeg, for the conversions).
PROCESS_CODE = re.compile(
    r"\bQProcess\b|\bposix_spawnp?\(|\bstartDetached\b|(?<![.\w>])system\(\s*[^)\s]|\bpopen\(|"
    r"\bf?exec(?:l|le|lp|v|ve|vp|vpe)\(|\bv?fork\("
)
STARTERS = {"core/audio_conversion.cpp"}
# The settings keys the program may use (the manual names them: the window, the columns, the preview volume, the
# conversion settings).
KNOWN_SETTINGS = {
    "window/geometry", "window/list_header", "window/list_header_weights", "window/list_header_columns", "audio/volume",
    "conversion/mp3", "conversion/aac", "conversion/vorbis", "conversion/flac", "conversion/wav", "conversion/alac",
}
# A key's constant, and an array of such constants. A settings call takes one of these as its key, by name, so that no
# key can be typed in place or come from anywhere else, whatever the settings object is called.
SETTINGS_CONSTANT = re.compile(r'constexpr\s+QLatin1StringView\s+(\w+)\("([^"]*)"\)')
CONSTANT_ARRAY = re.compile(r"constexpr\s+std::array\s+(\w+)\{([^}]*)\}")
SETTINGS_WORD = re.compile(r"\bQSettings\b")
# The two forms of a QSettings the sources use: a variable of the program's own settings, and a temporary for one call.
SETTINGS_VARIABLE = re.compile(r"QSettings\s+(\w+)\s*;")
SETTINGS_TEMPORARY = re.compile(r"QSettings\(\)(?=\s*\.)")
# A call on a settings object: reading or writing one key, nothing that moves, removes or clears keys.
SETTINGS_CALL = re.compile(r"\s*\.\s*(?:setValue|value)\(\s*(\w+)(?:\s*[,)]|\.at\()")
# The files that use QSettings, and the one that opens the browser.
SETTINGS_USERS = {"app/audio_preview.cpp", "app/conversion_settings.cpp", "app/drive_view.cpp", "app/main_window.cpp"}
BROWSER_OPENER = "app/user_manual.cpp"
# The audio player's source, wherever it is set: a file of this computer, read by PreviewFile, or nothing.
PLAYER_SOURCE = re.compile(r"\bsetSource(?:Device)?\b")
LOCAL_FILE = r"QUrl::fromLocalFile\((?:(?!\)\s*\.)[^;])*\)"
LOCAL_SOURCE = re.compile(rf"setSource\((?:{LOCAL_FILE}|QUrl\(\))\);|setSourceDevice\(m_file,\s*{LOCAL_FILE}\);")
# What the player is given as a device: the one class that opens a path of this computer.
DEVICE_SOURCE = re.compile(r"\bsetSourceDevice\b")
LOCAL_DEVICE = re.compile(r"\bPreviewFile\*\s+m_file\b")
# Qt's modules that make connections, as CMake asks for them: a target, or a component of find_package.
NETWORK_MODULES = r"(?:Network\w*|WebSockets|WebEngine\w*|WebView\w*|HttpServer)"
CMAKE_NETWORK = re.compile(rf"\bQt\d*(?:::)?{NETWORK_MODULES}\b|\bfind_package\([^)]*\b{NETWORK_MODULES}\b[^)]*\)|\bCURL\b")
# A line comment starts at a // that is no part of a web address (https://...).
LINE_COMMENT = re.compile(r"(?<!:)//")
WEBSITE = "https://tidystick.marekcupak.com"
URL_LITERAL = re.compile(r"https?://[^\s\"')]+")


# Comments, and strings and characters, which name things without doing them. A character literal is one character or
# escape and follows no digit, so that a digit separator (20'000) starts none.
COMMENT_STRING_OR_CHARACTER = re.compile(
    r"""(//[^\n]*|/\*.*?\*/)|("(?:\\.|[^"\\\n])*")|((?<![0-9])'(?:\\.|[^'\\\n])')""", re.DOTALL)


@functools.cache
def without_comments(text, strings_too=False):
    """The text without its comments, its lines kept; with `strings_too`, its strings and characters emptied."""
    def replaced(match):
        comment, string, _character = match.groups()
        if comment:
            return "\n" * comment.count("\n")
        if not strings_too:
            return match.group(0)
        return '""' if string else "0"
    return COMMENT_STRING_OR_CHARACTER.sub(replaced, text)


def is_declared(code, at):
    """Whether the function name at `at` stands in a declaration, behind its type, and not in a call."""
    before = LAST_WORD.search(code, max(0, code.rfind("\n", 0, at)), at)
    return before is not None and before.group(1) not in WORDS_BEFORE_A_CALL


def plain_calls(name, code):
    """The calls of PLAIN_CALL in the source `name`: no declaration, and none of the calls OWN_CALLS lists."""
    return [match for match in PLAIN_CALL.finditer(code) if not is_declared(code, match.start())
            and not code.startswith(OWN_CALLS.get(name, ()), match.start())]


@functools.cache
def file_variables(text):
    """The names of the QFile and QDir objects of a source, in the groups of FILE_VARIABLE."""
    return FILE_VARIABLE.findall(without_comments(text, strings_too=True))


def write_kind(match):
    """What a match of the write patterns is called in WRITERS: its text, without spaces and the member call's sign."""
    return re.sub(r"\s+", "", match.group()).lstrip(".->:")


def code_files(root):
    for folder in CODE_FOLDERS:
        for path in sorted((root / folder).rglob("*")):
            if path.suffix in CODE_SUFFIXES:
                yield path, path.read_text()


def settings_faults(name, text):
    """The faults of one file's use of QSettings, and the keys its calls name."""
    found = []
    keys = set()
    stripped = without_comments(text, strings_too=True)
    code = "\n".join("" if line.lstrip().startswith("#include") else line for line in stripped.split("\n"))
    constants = {}
    for constant, key in SETTINGS_CONSTANT.findall(without_comments(text)):
        constants.setdefault(constant, set()).add(key)
    known = {constant: values for constant, values in constants.items() if values <= KNOWN_SETTINGS}
    for array, listed in CONSTANT_ARRAY.findall(code):
        members = [member.strip() for member in listed.split(",") if member.strip()]
        if members and all(member in known for member in members):
            known[array] = set().union(*(known[member] for member in members))

    def fault(at, what):
        number = code.count("\n", 0, at) + 1
        found.append(f"settings_keys: {name}:{number}: {what}: {text.splitlines()[number - 1].strip()}")

    # Where each settings object is used: after a temporary, and at each mention of a variable.
    uses = []
    variables = set()
    declarations = set()
    for word in SETTINGS_WORD.finditer(code):
        temporary = SETTINGS_TEMPORARY.match(code, word.start())
        variable = SETTINGS_VARIABLE.match(code, word.start())
        if temporary:
            uses.append(temporary.end())
        elif variable:
            variables.add(variable.group(1))
            declarations.add(variable.start(1))
        else:
            fault(word.start(), "a QSettings in a form the check does not read")
    for variable in variables:
        uses.extend(mention.end() for mention in re.finditer(rf"\b{variable}\b", code)
                    if mention.start() not in declarations)
    for at in sorted(uses):
        call = SETTINGS_CALL.match(code, at)
        if call and call.group(1) in known:
            keys.update(known[call.group(1)])
        else:
            fault(at, "not a reading or writing of a known key's constant")
    return found, keys


@dataclass
class Findings:
    """What the checks find in one source file."""
    faults: list = field(default_factory=list)
    kinds_written: set = field(default_factory=set)
    starts_a_program: bool = False
    sets_a_source: bool = False
    uses_settings: bool = False
    settings: set = field(default_factory=set)


@functools.cache
def findings_of(name, text, files):
    """The Findings of one source file; `files` are the names of every QFile and QDir of the sources."""
    code = without_comments(text, strings_too=True)
    lines = code.split("\n")
    findings = Findings()
    found = findings.faults

    def fault(statement, at, what):
        found.append(f"{statement}: {name}:{code.count(chr(10), 0, at) + 1}: {what}")

    # Over the whole text, as a call may be wrapped onto a second line.
    file_move = re.compile(FILE_MOVE.format(names="|".join(files) or "(?!)"))
    for write in sorted((*WRITE_CODE.finditer(code), *file_move.finditer(code), *plain_calls(name, code)),
                        key=lambda match: match.start()):
        if MEMORY_STREAM.search(lines[code.count("\n", 0, write.start())]):
            continue
        kind = write_kind(write)
        findings.kinds_written.add(kind)
        if kind not in WRITERS.get(name, ()):
            fault("no_log_file", write.start(), f"a file written, changed or deleted where the sources do none of it: {kind}")
    for names in FILE_SYSTEM_NAMES.finditer(code):
        fault("no_log_file", names.start(), f"std::filesystem by another name than fs: {names.group()}")
    for source in PLAYER_SOURCE.finditer(code):
        findings.sets_a_source = True
        if not LOCAL_SOURCE.match(code, source.start()):
            fault("local_files_only", source.start(), code[source.start():].split(";", 1)[0])
    for process in PROCESS_CODE.finditer(code):
        findings.starts_a_program = True
        if name not in STARTERS:
            fault("no_network_code", process.start(), "a program started outside the conversions")
    for number, line in enumerate(text.splitlines(), 1):
        written = LINE_COMMENT.split(line, maxsplit=1)[0]
        if NETWORK_CODE.search(written):
            found.append(f"no_network_code: {name}:{number}: {line.strip()}")
        if LOG_FILE_CODE.search(written):
            found.append(f"no_log_file: {name}:{number}: {line.strip()}")
        for url in URL_LITERAL.findall(written):
            if url != WEBSITE:
                found.append(f"opens_only_on_a_click: {name}:{number}: an address other than the website's: {url}")
        if "openUrl" in written and name != BROWSER_OPENER:
            found.append(f"opens_only_on_a_click: {name}:{number}: a browser opened outside the manual's opener")
    if SETTINGS_WORD.search(code):
        findings.uses_settings = True
        of_settings, findings.settings = settings_faults(name, text)
        found.extend(of_settings)
    return findings


def faults(root=ROOT):
    sources = [(path.relative_to(root).as_posix(), text) for path, text in code_files(root)]
    files = tuple(sorted({one for _, text in sources for names in file_variables(text) for one in names if one}))
    findings = {name: findings_of(name, text, files) for name, text in sources}
    found = [fault for one in findings.values() for fault in one.faults]
    keys = set().union(*(one.settings for one in findings.values()))
    settings_users = {name for name, one in findings.items() if one.uses_settings}
    if keys != KNOWN_SETTINGS:
        found.append(f"settings_keys: the sources name {sorted(keys)}, the manual names {sorted(KNOWN_SETTINGS)}")
    if settings_users != SETTINGS_USERS:
        found.append(f"settings_keys: settings are used in {sorted(settings_users)}")
    for name, kinds in sorted(WRITERS.items()):
        for kind in sorted(kinds - (findings[name].kinds_written if name in findings else set())):
            found.append(f"no_log_file: {name} is listed as writing by {kind} and does not")
    for name in sorted(STARTERS - {name for name, one in findings.items() if one.starts_a_program}):
        found.append(f"no_network_code: {name} is listed as starting a program and starts none")
    if not any(one.sets_a_source for one in findings.values()):
        found.append("local_files_only: no source of the audio player is set anywhere: is it under another name?")
    code = [without_comments(text, strings_too=True) for _, text in sources]
    if any(DEVICE_SOURCE.search(one) for one in code) and not any(LOCAL_DEVICE.search(one) for one in code):
        found.append("local_files_only: the audio player's device is no PreviewFile")
    # The program links no Qt Network of its own. Over the whole text, as a command may be wrapped onto more lines.
    for path in (root / "CMakeLists.txt", *sorted((root / "cmake").glob("*.cmake"))):
        code = "\n".join(code_of(line) for line in path.read_text().splitlines())
        for asked in CMAKE_NETWORK.finditer(code):
            found.append(f"no_network_code: {path.relative_to(root)}:{code.count(chr(10), 0, asked.start()) + 1}: CMake asks "
                         f"for a network library: {' '.join(asked.group().split())}")
    return found


# What runs by itself: a service, a timer, a cron job, an autostart entry. In no package.
SCHEDULED_JOB = re.compile(r"systemd|systemctl|\.timer|\.service|cron|autostart", re.IGNORECASE)
# What makes a package run a script of its own, or makes apt run a command: in none of the program's packages but the
# one install script that writes the repository's section into Arch's pacman.conf.
SCRIPT = re.compile(
    r"CPACK_\w*_SCRIPT(?:_FILE)?\b|CONTROL_EXTRA|TRIGGERS|POST_INSTALL|PRE_INSTALL|POSTINST|PREINST|POSTRM|PRERM|\binstall=|"
    r"%(?:pre|post)(?:un|trans|untrans)?\b|%(?:file)?trigger|apt\.conf",
    re.IGNORECASE,
)
# What a package's own script never does: fetch something, or run a text or a program that is not in it.
FETCHED_CODE = re.compile(r"\b(?:curl|wget|eval|nohup|setsid)\b|\|\s*(?:sudo\s+)?(?:ba|da)?sh\b|\b(?:ba|da)?sh\s+-c\b")
# A comment of the manual: "test: file:name; file:name", each a file of tests/ that holds the name.
CITATION = re.compile(r"<!--\s*test:\s*(.*?)\s*-->")
# A statement of the section, up to the next one or the list's end, whether its </li> is there or not.
PRIVACY_ITEM = re.compile(r"<li\b[^>]*>(.*?)(?=<li\b|</ul>)", re.DOTALL)
MANUAL_ITEMS_OF_PRIVACY = 10
BINARY_SUFFIXES = {".png", ".svg", ".gz", ".webp"}

# The program's own package adds the repository (cmake/Packaging.cmake): the key and each family's source.
SOURCES = Path("packaging") / "sources"
KEY = SOURCES / "tidystick.asc"
CONFIG = Path("packaging") / "repository" / "repository.toml"
# Arch's install script, which adds the repository's section to pacman.conf and takes it out at the removal, and the
# line of the PKGBUILD that names it.
ARCH_INSTALL = SOURCES / "tidystick.install.in"
ARCH_INSTALL_LINE = "install=tidystick.install"
PACKAGING_CMAKE = Path("cmake") / "Packaging.cmake"
# Each source, with what makes its package manager refuse a package or index without a good signature (of a dnf source
# every section is read, DNF_CHECKS below).
SIGNATURE_REQUIRED = {
    SOURCES / "tidystick.sources.in": (r"^Signed-By: \S",),
    SOURCES / "tidystick.repo.in": (r"^\[tidystick\]$",),
    ARCH_INSTALL: (r"SigLevel = Required DatabaseRequired",),
}
# What would undo that in the same source: apt told to trust it all the same, dnf's checks switched off, a weaker SigLevel.
SIGNATURE_UNDONE = {
    ".sources.in": re.compile(r"^\s*(?:Trusted|Allow-[\w-]+)\s*:.*", re.MULTILINE | re.IGNORECASE),
    ".install.in": re.compile(r"\bSigLevel\s*=(?!\s*Required DatabaseRequired(?:\\n|'|\s*$)).*", re.MULTILINE),
}
# The keys every section of a dnf source holds, switched on.
DNF_CHECKS = ("gpgcheck", "repo_gpgcheck")
# Each source is a file of the package, so its removal takes it along: the install lines of cmake/Packaging.cmake; on
# Arch the install script takes the section out of pacman.conf before the removal. dnf's is a config file that an update
# leaves as the user changed it, so a repository switched off stays off.
SOURCE_INSTALLED = (r"DESTINATION /etc/apt/sources\.list\.d\)", r"DESTINATION /etc/yum\.repos\.d\)",
                    r"DESTINATION /etc/pacman\.d\)", r"%config\(noreplace\) /etc/yum\.repos\.d/tidystick\.repo")
ARCH_REMOVAL = (r"^pre_remove\(\) \{$", r"sed -i .*\[tidystick\].*/etc/pacman\.conf|/etc/pacman\.conf$")
# A version 4 key's fingerprint: SHA-1 over this octet, the public key packet's two-octet length and its body (RFC 4880,
# section 12.2).
FINGERPRINT_OCTET = 0x99
PUBLIC_KEY_TAG = 6


def text_files(paths):
    for path in paths:
        if path.is_file() and path.suffix not in BINARY_SUFFIXES:
            yield path, path.read_text(errors="replace").splitlines()


def code_of(line):
    return line.split("#", 1)[0]


def packaging_paths(root):
    return [root / "CMakeLists.txt", *sorted((root / "cmake").glob("*")), *sorted((root / "packaging").rglob("*"))]


def background_job_faults(root=ROOT):
    """no_background_job: no package holds a service, timer, cron job or autostart entry (by name or text), and the
    program's packages run no script of their own but Arch's install script of the repository's section."""
    found = []
    for path in packaging_paths(root):
        if path.is_file() and SCHEDULED_JOB.search(path.name):
            found.append(f"no_background_job: {path.relative_to(root)}: a scheduled job's file")
    for path, lines in text_files(packaging_paths(root)):
        name = path.relative_to(root)
        for number, line in enumerate(lines, 1):
            code = code_of(line)
            in_the_script = path == root / ARCH_INSTALL
            own_script = SCRIPT.search(code) and not in_the_script and code.strip() != ARCH_INSTALL_LINE
            if SCHEDULED_JOB.search(code) or own_script or (in_the_script and FETCHED_CODE.search(code)):
                found.append(f"no_background_job: {name}:{number}: {line.strip()}")
    return found


# The armor's checksum line: "=" and the four base64 letters of a 24-bit CRC (RFC 4880 section 6.2).
ARMOR_CHECKSUM_LENGTH = 5
# OpenPGP packet headers (RFC 4880 section 4.2): the new format's bit and tag, and its first length octet's ranges.
NEW_FORMAT_BIT = 0x40
NEW_FORMAT_TAG_MASK = 0x3F
TWO_OCTET_LENGTH_FIRST = 0xC0
PARTIAL_LENGTH_FIRST = 0xE0
FIVE_OCTET_LENGTH = 0xFF
# The old format: the tag in bits 2-5, the length type in bits 0-1 (1, 2 or 4 octets; 3, indeterminate, is no key's).
OLD_FORMAT_TAG_SHIFT = 2
OLD_FORMAT_TAG_MASK = 0x0F
OLD_FORMAT_LENGTH_MASK = 0x03
OLD_FORMAT_LENGTH_OCTETS = (1, 2, 4)


def key_fingerprint(armored):
    """The fingerprint of the first key of an armored OpenPGP public key, in capital hex."""
    lines = armored.strip().splitlines()
    body = lines[lines.index("") + 1:]
    body = [line.strip() for line in body if not line.startswith("-----")]
    # The armor's checksum is the last line, "=" and four letters; a line of the body may be padding alone.
    if body and len(body[-1]) == ARMOR_CHECKSUM_LENGTH and body[-1].startswith("="):
        body = body[:-1]
    data = base64.b64decode("".join(body))
    header = data[0]
    if header & NEW_FORMAT_BIT:
        tag, length, start = header & NEW_FORMAT_TAG_MASK, data[1], 2
        if length == FIVE_OCTET_LENGTH:
            length, start = int.from_bytes(data[2:6], "big"), 6
        elif length >= PARTIAL_LENGTH_FIRST:
            raise ValueError("the key's first packet has a partial body length, which a key packet never has")
        elif length >= TWO_OCTET_LENGTH_FIRST:
            length, start = ((data[1] - TWO_OCTET_LENGTH_FIRST) << 8) + data[2] + TWO_OCTET_LENGTH_FIRST, 3
    else:
        tag, kind = (header >> OLD_FORMAT_TAG_SHIFT) & OLD_FORMAT_TAG_MASK, header & OLD_FORMAT_LENGTH_MASK
        size = OLD_FORMAT_LENGTH_OCTETS[kind]
        length, start = int.from_bytes(data[1:1 + size], "big"), 1 + size
    if tag != PUBLIC_KEY_TAG:
        raise ValueError("the file does not start with a public key")
    key = data[start:start + length]
    return hashlib.sha1(bytes([FINGERPRINT_OCTET]) + len(key).to_bytes(2, "big") + key).hexdigest().upper()


def undone_signatures(source, text):
    """What in a source's text takes back the signature it requires, or a part of it that requires none."""
    found = []
    for ending, undone in SIGNATURE_UNDONE.items():
        if source.name.endswith(ending):
            found.extend(f"does not require the signature: {match.group().strip()}" for match in undone.finditer(text))
    if source.name.endswith(".sources.in"):
        # apt's sources are paragraphs apart by an empty line, a source each.
        lines = "\n".join(line for line in text.splitlines() if not line.startswith("#"))
        found.extend(f"a source without Signed-By: {paragraph.split(chr(10), 1)[0]}"
                     for paragraph in re.split(r"\n\s*\n", lines)
                     if paragraph.strip() and not re.search(r"^Signed-By: \S", paragraph, re.MULTILINE))
    if source.name.endswith(".repo.in"):
        repositories = configparser.ConfigParser(interpolation=None)
        try:
            repositories.read_string(text)
        except configparser.Error as error:
            return [*found, f"is no dnf source: {' '.join(str(error).split())}"]
        found.extend(f"[{section}] does not switch {check} on" for section in repositories.sections()
                     for check in DNF_CHECKS if repositories[section].get(check) != "1")
    return found


def package_source_faults(root=ROOT):
    """package_adds_the_signed_repository: the program's package holds the repository's key, the one the repository is
    signed with (repository.toml's fingerprint), and each family's source as a file of the package, which requires the
    repository's signature."""
    found = []
    name = "package_adds_the_signed_repository"
    for source, patterns in SIGNATURE_REQUIRED.items():
        path = root / source
        text = path.read_text() if path.is_file() else ""
        for pattern in patterns:
            if not re.search(pattern, text, re.MULTILINE):
                found.append(f"{name}: {source} lacks {pattern}")
        found.extend(f"{name}: {source}: {fault}" for fault in undone_signatures(source, text))
    cmake = (root / PACKAGING_CMAKE).read_text() if (root / PACKAGING_CMAKE).is_file() else ""
    for pattern in SOURCE_INSTALLED:
        if not re.search(pattern, cmake):
            found.append(f"{name}: {PACKAGING_CMAKE} installs no source by {pattern}")
    removal = (root / ARCH_INSTALL).read_text() if (root / ARCH_INSTALL).is_file() else ""
    for pattern in ARCH_REMOVAL:
        if not re.search(pattern, removal, re.MULTILINE):
            found.append(f"{name}: {ARCH_INSTALL} lacks {pattern}")
    config = (root / CONFIG).read_text() if (root / CONFIG).is_file() else ""
    wanted = re.search(r'^key_fingerprint = "([0-9A-F ]+)"', config, re.MULTILINE)
    try:
        held = key_fingerprint((root / KEY).read_text())
    except (OSError, ValueError, IndexError, binascii.Error) as error:
        found.append(f"{name}: {KEY} is no public key: {error}")
    else:
        if wanted is None or held != wanted.group(1).replace(" ", ""):
            found.append(f"{name}: {KEY} is the key {held}, not the repository's of {CONFIG}")
    return found


# The manual's pages and stylesheet (help/): every address in them is a file beside them; the stylesheet's pictures are
# drawn inline.
HELP = Path("help")
# The attributes the pages may use: those that hold an address, and the others. Any other is refused, as it may load
# something too (a style, a handler such as onclick, a poster, a form's action, a meta refresh's http-equiv).
ADDRESS_ATTRIBUTES = {"href", "src", "srcset"}
PLAIN_ATTRIBUTES = {"alt", "charset", "class", "content", "height", "hreflang", "id", "lang", "media", "name", "rel", "width"}
# Elements that load or run something by themselves, or change where the addresses lead.
REFUSED_TAGS = {"base", "embed", "iframe", "object", "script", "style"}
# In the stylesheet: a picture drawn inline, taken out first, and what then still names an address.
INLINE_PICTURE = re.compile(r"""url\(\s*(?:"data:[^"]*"|'data:[^']*')\s*\)""")
STYLE_COMMENT = re.compile(r"/\*.*?\*/", re.DOTALL)
STYLE_ADDRESS = re.compile(r"url\(|@import|image-set\(|//|\\")


class PageReader(HTMLParser):
    """Collects every element of a page with its line and attributes, read as a browser reads them."""

    def __init__(self, text):
        super().__init__()
        self.elements = []
        self.feed(text)
        self.close()

    def handle_starttag(self, tag, attrs):
        self.elements.append((self.getpos()[0], tag, attrs))


def manual_page_faults(root=ROOT):
    """manual_loads_nothing_online: the manual's pages name only files beside them (no scheme, no host, no address from
    the root) and in-page links, and the stylesheet only pictures drawn inline."""
    found = []
    name = "manual_loads_nothing_online"
    pages = sorted((root / HELP).rglob("*.html"))
    if not pages:
        found.append(f"{name}: no page in {HELP}")
    for page in pages:
        for line, tag, attributes in PageReader(page.read_text()).elements:
            where = f"{name}: {page.relative_to(root)}:{line}"
            if tag in REFUSED_TAGS:
                found.append(f"{where}: <{tag}>")
            for attribute, value in attributes:
                if attribute not in ADDRESS_ATTRIBUTES:
                    if attribute not in PLAIN_ATTRIBUTES:
                        found.append(f"{where}: an attribute the manual does not use: {attribute}")
                    continue
                for address in (part.split()[0] for part in (value or "").split(",") if part.strip()):
                    target = (page.parent / address.split("#", 1)[0]).resolve()
                    if ":" in address or address.startswith(("/", "\\")) or \
                            (not address.startswith("#") and not target.is_file()):
                        found.append(f"{where}: {address}")
    for sheet in sorted((root / HELP).rglob("*.css")):
        # What is taken out leaves its lines, so that the numbers stay.
        rules = sheet.read_text()
        for drawn in (STYLE_COMMENT, INLINE_PICTURE):
            rules = drawn.sub(lambda match: "\n" * match.group().count("\n"), rules)
        for number, line in enumerate(rules.splitlines(), 1):
            if STYLE_ADDRESS.search(line):
                found.append(f"{name}: {sheet.relative_to(root)}:{number}: {line.strip()}")
    return found


def section_of(page, name):
    return page.split(f'<h2 id="{name}">', 1)[1].split("<h2", 1)[0]


def manual_faults(root=ROOT):
    """manual: each statement of the English Privacy section names its test in one comment, each named test is there, and
    every language has the same number of statements."""
    found = []
    english = (root / HELP / "en/index.html").read_text()
    privacy = section_of(english, "privacy")
    for item in PRIVACY_ITEM.findall(privacy):
        if len(CITATION.findall(item)) != 1:
            found.append(f"manual: a statement without its test, or with more than one comment: {' '.join(item.split())}")
    for citation in CITATION.findall(privacy) + CITATION.findall(section_of(english, "language")):
        for pair in citation.split(";"):
            name, _, check = pair.strip().partition(":")
            path = root / "tests" / name
            if not check or not path.is_file() or check not in path.read_text():
                found.append(f"manual: cited test not found: {pair.strip()}")
    for language in ("en", "sk", "de"):
        page = HELP / language / "index.html"
        items = len(PRIVACY_ITEM.findall(section_of((root / page).read_text(), "privacy")))
        if items != MANUAL_ITEMS_OF_PRIVACY:
            found.append(f"manual: {page} has {items} privacy statements, {MANUAL_ITEMS_OF_PRIVACY} expected")
    return found


def main():
    found = faults() + background_job_faults() + package_source_faults() + manual_page_faults() + manual_faults()
    for fault in found:
        print(fault, file=sys.stderr)
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
