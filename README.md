<!--
SPDX-FileCopyrightText: 2026 Marek Cupak
SPDX-License-Identifier: GPL-3.0-or-later
-->

# Tidystick

Tidystick is a free Linux program that puts the files on a USB stick or SD card (FAT32 or exFAT) in the order you want. Many car radios, standalone players and hi-fi systems do not sort by name: they play the files in the order the stick stores them. Tidystick shows that order, lets you change it by sorting or dragging, and writes it to the stick, without administrator rights.

![The Tidystick window: the files of a stick in the order a player plays them, with titles, track numbers and lengths](help/images/stick-en.webp)

It also renames, numbers, deletes, plays and converts files, and prepares a stick or card for a player. The [manual](https://tidystick.marekcupak.com/manual/) shows how. The window is in English, Slovak and German.

## Install

Packages for Debian 13, Ubuntu 26.04, Fedora 44 and Arch Linux are on the [download page](https://tidystick.marekcupak.com/download/). They add Tidystick's signed repository, so updates come with those of your system.

## Build

Tidystick is written in C++23 with Qt 6.8 or later and needs GCC 14.2, CMake 3.25 and TagLib 2.0 or later. On Debian 13 or Ubuntu 26.04:

```
sudo apt install cmake make g++ pkgconf python3 gzip qt6-base-dev qt6-tools-dev qt6-l10n-tools qt6-multimedia-dev libtag-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
build/tidystick
```

It runs with UDisks2, prepares drives with dosfstools and exfatprogs, and converts audio files with ffmpeg. How the packages are built is in [docs/packaging.md](docs/packaging.md).

## About this repository

Development goes on elsewhere; each release is one commit here, with its tag. The code, its tests and its documentation are written with AI models (Anthropic's Claude) under the author's direction. The author decides what the program does, uses it on real sticks and cards, and answers for it.

Reports of faults are welcome as issues. For code, see [CONTRIBUTING.md](CONTRIBUTING.md).

## Licence

Copyright 2026 Marek Cupak. Free software under the GNU General Public License, version 3 or later ([LICENSE](LICENSE)), with no warranty.
