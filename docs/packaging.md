<!--
SPDX-FileCopyrightText: 2026 Marek Cupak
SPDX-License-Identifier: GPL-3.0-or-later
-->

# Packaging

What the packages hold and how they are built. Nobody has to build one: the released packages are on the [download page](https://tidystick.marekcupak.com/download/).

## What every install puts out

`cmake/Packaging.cmake` installs, besides `tidystick` and its icon, the desktop file, the AppStream metainfo `com.marekcupak.tidystick.metainfo.xml`, the man page and `copyright`. The user manual is on the website (Help > Manual opens it). `tidystick-sort` is a test driver and is not installed.

At run time the program needs UDisks2 and, to prepare a drive, `mkfs.vfat` (dosfstools) and `mkfs.exfat` (exfatprogs), which UDisks2 runs. Audio tags are read by TagLib, audio previews play through Qt Multimedia and its ffmpeg plugin, and conversions run the program `ffmpeg`; without it the conversion commands are greyed. Qt's own texts in Slovak and German come from the distribution's package of Qt translations.

## Releases

The supported releases are Debian 13 (the oldest: Qt 6.8, GCC 14.2), Ubuntu 26.04, Fedora 44 and Arch Linux. Ubuntu takes the package built on Debian 13. `tools/release_packages.py` builds, checks and tests in podman containers of these releases, from the committed tree and without network; its head describes every command:

```
tools/release_packages.py image debian-13
tools/release_packages.py test debian-13
tools/release_packages.py package --out /tmp/tidystick-packages debian-13
```

The last one is for a commit with a release's tag. For a commit of your own add `--trial`: a package is built only when the version history dates the version as the day of the commit, and `--trial` leaves that check out.

The release notes in the metainfo and in the packages' changelogs are taken from `history/` by `tools/release_notes.py`; a version without its entry in all three languages stops the configure.

If you pass a package on, name yourself as its maintainer: `-DTIDYSTICK_MAINTAINER="Name <address>"`.

## Repositories

The package adds Tidystick's signed repository as package files, so that updates arrive with the system's own; removing the package removes it. The templates are in `packaging/sources/`, and the address, the key's fingerprint and the releases served are in `packaging/repository/repository.toml`. A package for a repository of your own needs other values there.

- Debian and Ubuntu: `/usr/share/keyrings/tidystick-archive-keyring.asc` and `/usr/share/tidystick/tidystick.sources`, linked from `/etc/apt/sources.list.d/`.
- Fedora: `/etc/yum.repos.d/tidystick.repo` and `/etc/pki/rpm-gpg/RPM-GPG-KEY-tidystick`.
- Arch: `/etc/pacman.d/tidystick-mirrorlist`, `/usr/share/tidystick/tidystick.key`, and an install script that writes the section `[tidystick]` into `pacman.conf` and takes it out at the removal.

The package replaces `tidystick-repository`, a separate package that added the repository up to version 1.2.3.

## Building without a container

The presets below stop when the version history (`history/`) dates the version other than the day of the build. For a release, give the day of its commit; the commands below take it from there:

```
export SOURCE_DATE_EPOCH="$(git log -1 --format=%ct)"
```

For a source you changed, add `-DTIDYSTICK_TRIAL_BUILD=ON` to `cmake --preset ...` instead, which leaves the check out.

## .deb

```
cmake --preset package
cmake --build --preset package
cpack --preset package
```

The file is written to `build/package/out/`. Beside the packages for a build this needs `dpkg-dev`; `lintian`, `desktop-file-utils` and `appstream` check it.

## .rpm

The same with the preset `rpm`; it needs `rpm-build`, and `rpmlint` checks it. The file is written to `build/rpm/out/`.

## Arch

`cmake --preset arch`, `cmake --build --preset arch`, then `makepkg --nodeps` in `build/arch/packaging`, which packs the built files.
