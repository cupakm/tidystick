#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
"""Builds and tests Tidystick on each supported distribution release, in podman containers of that release (its own
compiler and Qt), from the committed tree: a package for each, linted there.

usage: release_packages.py image RELEASE...                 makes the build images (localhost/tidystick-build:RELEASE)
       release_packages.py package --out FOLDER RELEASE...  builds and lints the packages, into FOLDER
       release_packages.py test RELEASE...                  builds everything and runs the tests that need no drive

RELEASE is one of RELEASES below, or `all`. `image` always takes the newest packages; `image --base
'some/image:{release}'` starts from other images than the distributions' own. The tree is `git archive` of --commit
(HEAD): nothing uncommitted. `package` is for a commit of the day its version is dated in the version history; --trial
leaves that check out. Everything runs at idle CPU weight.
Needs podman and systemd-run; nothing is installed on this computer.
"""
import argparse
import contextlib
import re
import subprocess
import sys
import tempfile
from pathlib import Path

# Beside this script, also where Python runs it isolated (-I).
sys.path.insert(0, str(Path(__file__).resolve().parent))
from languages import LANGUAGES

CHECKOUT = Path(__file__).resolve().parent.parent
IMAGE = "localhost/tidystick-build"
BUILD_SECONDS = 1800
IMAGE_SECONDS = 3600
# What a container that was told to stop gets before it is killed.
STOP_SECONDS = 30
# Of a word of a command that is printed.
SHOWN_LETTERS = 80
# The whole command and what it starts, below everything else that wants the processor.
IDLE = ["systemd-run", "--user", "--scope", "--quiet", "--property=CPUWeight=idle", "--"]

APT_INSTALL = ("apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends "
               "cmake make g++ pkgconf qt6-base-dev qt6-tools-dev qt6-l10n-tools qt6-multimedia-dev libtag-dev dpkg-dev file lintian "
               "desktop-file-utils appstream python3 dosfstools exfatprogs dbus-daemon ffmpeg && rm -rf /var/lib/apt/lists/*")
DNF_INSTALL = ("dnf install -y --setopt=install_weak_deps=False cmake make gcc-c++ pkgconf-pkg-config qt6-qtbase-devel qt6-qttools-devel qt6-qtmultimedia-devel taglib-devel "
               "rpm-build rpmlint desktop-file-utils appstream python3 procps-ng dosfstools exfatprogs dbus-daemon ffmpeg-free "
               + " ".join(f"langpacks-core-{code}" for code in LANGUAGES[1:]) + " && dnf clean all")
# lupdate of qt6-tools links clang and Qt QML, which Arch leaves out.
PACMAN_INSTALL = ("pacman -Syu --noconfirm --needed base-devel cmake qt6-base qt6-tools qt6-multimedia taglib namcap desktop-file-utils "
                  "clang qt6-declarative appstream python dosfstools exfatprogs ffmpeg && rm -rf /var/cache/pacman/pkg/* && "
                  "(id builder || useradd --create-home builder)")

DESKTOP_CHECKS = """
desktop-file-validate packaging/tidystick.desktop
echo 'desktop-file-validate: clean'
appstreamcli validate --no-net --pedantic build/{preset}/packaging/com.marekcupak.tidystick.metainfo.xml
echo 'appstreamcli: clean'
"""
CPACK = """
cmake --preset {preset} -DTIDYSTICK_PACKAGE_RELEASE='{release}' {trial}
cmake --build --preset {preset} -j"$(nproc)"
cpack --preset {preset}
"""
DEB_PACKAGE = CPACK + DESKTOP_CHECKS + """
# Gates on errors (--fail-on error): warnings and hints are printed and do not fail it.
lintian --allow-root -I --pedantic --fail-on error build/package/out/*.deb
echo 'lintian: clean'
dpkg-deb -I build/package/out/*.deb
cp build/package/out/*.deb /out/
"""
RPM_PACKAGE = CPACK + DESKTOP_CHECKS + """
# Gates on errors: rpmlint's status is non-zero on error-level findings alone.
rpmlint build/rpm/out/*.rpm
echo 'rpmlint: clean'
rpm -qp --requires --recommends build/rpm/out/*.rpm
cp build/rpm/out/*.rpm /out/
"""
# What namcap cannot see the use of: the programs reached through UDisks.
NAMCAP_KNOWN = ("udisks2", "dosfstools", "exfatprogs")
# namcap exits 0 whatever it finds, so its error lines gate here, apart from those about NAMCAP_KNOWN. Braces doubled,
# as the package scripts are filled by str.format.
NAMCAP_GATE = """
lint_namcap() {{
    said=$(mktemp)
    # Its status is asked for, as `set -e` does not reach a function called in a list of commands.
    namcap "$@" > "$said" || exit 1
    cat "$said"
    if grep ' E: ' "$said" | grep -Ev "'(""" + "|".join(NAMCAP_KNOWN) + """)'"; then
        echo 'namcap: errors'
        exit 1
    fi
    echo 'namcap: clean'
}}
"""
ARCH_PACKAGE = NAMCAP_GATE + """
cmake --preset arch -DTIDYSTICK_PACKAGE_RELEASE='{release}' {trial}
cmake --build --preset arch -j"$(nproc)"
""" + DESKTOP_CHECKS + """
chown -R builder build
(cd build/arch/packaging && lint_namcap PKGBUILD && runuser -u builder -- makepkg --nodeps --noconfirm)
lint_namcap build/arch/packaging/*.pkg.tar.zst
cp build/arch/packaging/*.pkg.tar.zst /out/
"""
# What --trial adds to a package's configure.
TRIAL_CONFIGURE = "-DTIDYSTICK_TRIAL_BUILD=ON"
# With the flags of the package, and every test.
TEST = """
cmake --preset {preset} -B build/tests -DTIDYSTICK_PACKAGE=OFF -DBUILD_TESTING=ON
cmake --build build/tests -j"$(nproc)"
# No UDisks here: what needs it skips itself, the rest must pass. Not as root, who may read every file.
chown -R nobody build
HOME=/tmp runuser -u nobody -- ctest --test-dir build/tests -j"$(nproc)" --output-on-failure
"""

FAMILIES = {
    "deb": {"install": APT_INSTALL, "preset": "package", "package": DEB_PACKAGE},
    "rpm": {"install": DNF_INSTALL, "preset": "rpm", "package": RPM_PACKAGE},
    "arch": {"install": PACMAN_INSTALL, "preset": "arch", "package": ARCH_PACKAGE},
}
# The package revision of the version: 1, as every change handed out gets a version of its own; above 1 for a
# rebuild of the same source (a library of a new name on Arch), or of a version installed somewhere before it was
# published, as the system would keep the old build under the same number. 1 again with the next version.
PACKAGE_RELEASE = 1
# The tag in the package's own release keeps the files of two releases apart; `~` sorts before the plain number, so a
# build for an older release is replaced by that of a newer one. A release without one is built and tested here,
# for the faults its newer Qt and GCC show, and packaged by none: Ubuntu 26.04 installs Debian 13's .deb, as
# its libraries are the same packages in newer versions.
RELEASES = {
    "debian-13": {"family": "deb", "image": "docker.io/library/debian:13", "release": f"{PACKAGE_RELEASE}~deb13"},
    "ubuntu-26.04": {"family": "deb", "image": "docker.io/library/ubuntu:26.04"},
    "fedora-44": {"family": "rpm", "image": "docker.io/library/fedora:44", "release": f"{PACKAGE_RELEASE}.fc44"},
    "arch": {"family": "arch", "image": "docker.io/library/archlinux:latest", "release": f"{PACKAGE_RELEASE}"},
}
# The version line of CMakeLists.txt.
VERSION_LINE = re.compile(r"^project\(tidystick VERSION (\d+\.\d+\.\d+)\b", re.MULTILINE)


def run(command, seconds):
    print("+", *(word if len(word) <= SHOWN_LETTERS else word[:SHOWN_LETTERS] + "..." for word in command), flush=True)
    status = subprocess.run([*IDLE, "timeout", f"--kill-after={STOP_SECONDS}", str(seconds), *command], check=False).returncode
    if status != 0:
        raise SystemExit(f"{command[0]} {command[1]} ended with status {status}")


def make_image(name, arguments):
    family = FAMILIES[RELEASES[name]["family"]]
    base = arguments.base.format(release=name) if arguments.base else RELEASES[name]["image"]
    # chroot: the build's processes stay in this scope, at its weight.
    run(["podman", "build", "--isolation=chroot", "--no-cache", "--pull=never" if arguments.base else "--pull=newer",
         "-t", f"{IMAGE}:{name}", "--build-arg", f"BASE={base}", "--build-arg", f"INSTALL={family['install']}",
         "-f", str(CHECKOUT / "packaging/containers/Containerfile"), str(CHECKOUT / "packaging/containers")], IMAGE_SECONDS)


@contextlib.contextmanager
def committed_tree(commit):
    """The tree of the commit in a folder of its own, and the commit's time."""
    time = subprocess.run(["git", "-C", str(CHECKOUT), "log", "-1", "--format=%ct", commit],
                          check=True, capture_output=True, text=True).stdout.strip()
    with tempfile.TemporaryDirectory(prefix="tidystick-build-", ignore_cleanup_errors=True) as folder:
        archive = subprocess.run(["git", "-C", str(CHECKOUT), "archive", commit], check=True, capture_output=True)
        subprocess.run(["tar", "-x", "-C", folder], input=archive.stdout, check=True)
        yield folder, time


def version_of(commit):
    text = subprocess.run(["git", "-C", str(CHECKOUT), "show", f"{commit}:CMakeLists.txt"],
                          check=True, capture_output=True, text=True).stdout
    found = VERSION_LINE.search(text)
    if found is None:
        raise SystemExit(f"no version line in CMakeLists.txt of {commit}")
    return found.group(1)


def commit_of(revision):
    """The commit a revision names, or None."""
    found = subprocess.run(["git", "-C", str(CHECKOUT), "rev-parse", "--verify", "--quiet", f"{revision}^{{commit}}"],
                           check=False, capture_output=True, text=True).stdout.strip()
    return found or None


def in_container(name, script, commit, out=None):
    """Runs the script in the commit's tree, in the release's container; OUT, if given, is its /out."""
    with committed_tree(commit) as (tree, time):
        # cgroups=disabled: the container stays in this scope, at its weight. The tree is copied inside, so that what
        # another user of the container owns is gone with it.
        run(["podman", "run", "--rm", "--init", f"--timeout={BUILD_SECONDS}", "--cgroups=disabled", "--network=none", "-e", f"SOURCE_DATE_EPOCH={time}",
             "-e", "LC_ALL=C.UTF-8", "-v", f"{tree}:/tree:ro", *(["-v", f"{out}:/out"] if out else []), f"{IMAGE}:{name}",
             "sh", "-ec", "cp -r /tree /tmp/tidystick && chmod 755 /tmp/tidystick && cd /tmp/tidystick\n" + script], BUILD_SECONDS + STOP_SECONDS)


def package_script(name, trial=False):
    release = RELEASES[name]
    family = FAMILIES[release["family"]]
    return family["package"].format(preset=family["preset"], release=release["release"], trial=TRIAL_CONFIGURE if trial else "")


def test_script(name):
    return TEST.format(preset=FAMILIES[RELEASES[name]["family"]]["preset"])


def make_package(name, arguments):
    if "release" not in RELEASES[name]:
        print(f"{name}: no package of its own, it installs another release's", flush=True)
        return
    arguments.out.mkdir(parents=True, exist_ok=True)
    # Made in a folder of its own first, so that a failed build leaves nothing half made.
    with tempfile.TemporaryDirectory(prefix=".making-", dir=arguments.out) as making:
        in_container(name, package_script(name, arguments.trial), arguments.commit, Path(making))
        for made in list(Path(making).iterdir()):
            print(made.replace(arguments.out / made.name))


def run_tests(name, arguments):
    in_container(name, test_script(name), arguments.commit)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    actions = {"image": make_image, "package": make_package, "test": run_tests}
    parser.add_argument("action", choices=actions)
    parser.add_argument("names", nargs="+", choices=[*RELEASES, "all"], metavar="RELEASE")
    parser.add_argument("--base", help="image: what to start from, {release} filled in")
    parser.add_argument("--commit", default="HEAD")
    parser.add_argument("--out", type=Path, help="package: the folder the files go to")
    parser.add_argument("--trial", action="store_true", help="package: though the version history dates the version otherwise")
    arguments = parser.parse_args()
    if arguments.action == "package":
        if arguments.out is None:
            parser.error("package needs --out FOLDER")
        arguments.out = arguments.out.resolve()
    elif arguments.out or arguments.trial:
        parser.error("--out and --trial are for package")
    commit = commit_of(arguments.commit)
    if commit is None:
        parser.error(f"{arguments.commit} is no commit")
    arguments.commit = commit
    for name in RELEASES if "all" in arguments.names else arguments.names:
        actions[arguments.action](name, arguments)
    return 0


if __name__ == "__main__":
    sys.exit(main())
