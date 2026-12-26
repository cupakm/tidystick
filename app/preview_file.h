// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "background.h"

#include <QIODevice>

#include <filesystem>
#include <memory>

namespace tidystick {

// A file for the audio player, read by a thread of its own: the player waits for its reads on the window's thread, when
// it stops or takes another file, and a read of a failing drive can hang for as long as the kernel tries again. let_go()
// ends every read the player waits for at once; the file is closed when the read of the thread has ended too.
class PreviewFile : public QIODevice {
    Q_OBJECT

public:
    explicit PreviewFile(std::filesystem::path path, QObject* parent = nullptr);
    ~PreviewFile() override;
    Q_DISABLE_COPY_MOVE(PreviewFile)

    // Opens the file, reads what the player asks for and closes it once it is let go. Until it runs the player waits. It
    // may outlive this object.
    [[nodiscard]] Background::Job reading() const;
    // No read gives anything from now on, one that is waited for neither.
    void let_go();

    // Waits until the file is open; 0 for one that cannot be read.
    [[nodiscard]] qint64 size() const override;

protected:
    qint64 readData(char* data, qint64 size_limit) override;
    // Never written.
    qint64 writeData(const char* data, qint64 size) override;

private:
    struct Exchange;
    // Shared with the thread that reads.
    std::shared_ptr<Exchange> m_exchange;
};

} // namespace tidystick
