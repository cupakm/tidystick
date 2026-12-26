// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "background.h"

#include <QMetaObject>

#include <chrono>
#include <utility>

namespace tidystick {

Background::Background(QObject* parent) : QObject(parent) {
    std::promise<void> end;
    end.set_value();
    m_ended = end.get_future().share();
}

Background::~Background() {
    drop();
    // The last thread has waited for those before it.
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

void Background::start(Job job) {
    drop();
    std::promise<void> end;
    m_ended = end.get_future().share();
    m_thread = std::jthread([this, before = std::move(m_thread), job = std::move(job), end = std::move(end),
                             number = m_number.load()](const std::stop_token& stop) mutable {
        if (before.joinable()) {
            before.join();
        }
        // One dropped while it waited does nothing.
        if (number == m_number) {
            job(stop, [this, number](std::function<void()> function) {
                QMetaObject::invokeMethod(
                    this,
                    [this, number, function = std::move(function)] {
                        if (number == m_number) {
                            function();
                        }
                    },
                    Qt::QueuedConnection);
            });
        }
        end.set_value();
    });
}

void Background::drop() {
    ++m_number;
    m_thread.request_stop();
}

bool Background::has_ended() const {
    return m_ended.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

} // namespace tidystick
