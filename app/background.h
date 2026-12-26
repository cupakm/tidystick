// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QObject>

#include <atomic>
#include <functional>
#include <future>
#include <stop_token>
#include <thread>

namespace tidystick {

// Runs one job at a time on a thread of its own; what it has to say comes back through the event loop. Only its
// destruction waits for a job: one that reads a failing drive can hang for as long as the kernel tries again.
class Background : public QObject {
    Q_OBJECT

public:
    // Called on the job's thread; runs the function on the thread of this object, unless the job was dropped before.
    using Post = std::function<void(std::function<void()>)>;
    using Job = std::function<void(const std::stop_token& stop, const Post& post)>;

    explicit Background(QObject* parent = nullptr);
    ~Background() override;
    Q_DISABLE_COPY_MOVE(Background)

    // Drops the job before it; the new one begins once that has ended.
    void start(Job job);
    // The job is asked to end; its posts still arrive.
    void request_stop() { m_thread.request_stop(); }
    // Asks it to end and lets none of its posts arrive; it may go on for a while.
    void drop();
    // No job runs, a dropped one neither.
    [[nodiscard]] bool has_ended() const;
    // Ready once the last job started, and with it all before it, has ended.
    [[nodiscard]] std::shared_future<void> ended() const { return m_ended; }

private:
    std::jthread m_thread;
    std::shared_future<void> m_ended;
    // Posts of a dropped job carry an older number.
    std::atomic<int> m_number = 0;
};

} // namespace tidystick
