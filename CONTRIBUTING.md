<!--
SPDX-FileCopyrightText: 2026 Marek Cupak
SPDX-License-Identifier: GPL-3.0-or-later
-->

# Contributing code

Open an issue and agree on the change before you write code. Pull requests nobody agreed on may be closed.

Development goes on elsewhere, so an agreed change appears here with the next release, with your name in the commit message.

Sign off every commit with `git commit -s`. By that you state the [Developer Certificate of Origin](https://developercertificate.org/): you wrote the change, or may pass it on, under the project's licence, GPL-3.0-or-later. You keep the copyright in your work.

If you used AI tools, name them. Understand and test what you send, and be ready to answer questions about it.

Build and test:

```
cmake -S . -B build
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

A changed behaviour comes with a test that fails without the change. [docs/development.md](docs/development.md) says what the tests need and where things are.
