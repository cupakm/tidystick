<!--
SPDX-FileCopyrightText: 2026 Marek Cupak
SPDX-License-Identifier: GPL-3.0-or-later
-->

# Development

| Folder | Holds |
| --- | --- |
| `core/` | reading and writing a drive: the order, copies, deletions, conversions |
| `drives/` | finding, mounting, ejecting and preparing drives through UDisks2 |
| `app/` | the window |
| `i18n/` | the Slovak and German texts, and the English plural forms |
| `help/`, `history/` | the manual and the version history |
| `docs/design/` | how the parts work and why; `core-write.md` is the one to read before a change to what writes to a drive |

`tidystick` opens the sticks that are plugged in. `build/window_demo FOLDER` shows the window with a folder in place of a drive.

## Tests

Beside the packages for a build they need dosfstools, exfatprogs, ffmpeg and dbus-daemon. No test touches a real drive.

`drives_on_images_test`, `write_on_images`, `sort_on_images` and `privacy_check` mount image files through UDisks2, which needs a login session on a desktop; the second and the last also need PipeWire and WirePlumber, and the last strace. Without these they are reported as skipped, which is not a pass.

With podman, the last commit is built and tested on Debian 13, the oldest supported system, by:

```
tools/release_packages.py image debian-13
tools/release_packages.py test debian-13
```

## Texts and files

- Texts in the window use everyday words (stick, card, order). After changing one, run `cmake --build build --target tidystick_lupdate` and complete the Slovak and German files, or say that you do not speak them.
- A source file starts with the two SPDX lines; `reuse lint` must pass.
