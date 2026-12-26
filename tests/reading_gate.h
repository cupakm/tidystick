// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Holds one kind of the window's readings, as a failing drive does: a fake linked over the function that reads goes
// through the gate of its kind first.
#pragma once

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <utility>

// While there is one, each reading of that kind waits until open(). A reading waits at most `longest_hold`, so that a
// window that waits for it on its own thread fails the test instead of hanging it.
template <typename Reading>
class ReadingGate {
public:
    ReadingGate() { set_current(m_state); }
    ~ReadingGate() {
        set_current(nullptr);
        open();
    }
    ReadingGate(const ReadingGate&) = delete;
    ReadingGate& operator=(const ReadingGate&) = delete;
    ReadingGate(ReadingGate&&) = delete;
    ReadingGate& operator=(ReadingGate&&) = delete;

    // A reading waits right now.
    [[nodiscard]] bool holds() const {
        const std::scoped_lock lock(m_state->mutex);
        return m_state->held > 0;
    }
    void open() {
        const std::scoped_lock lock(m_state->mutex);
        m_state->open = true;
        m_state->opened.notify_all();
    }

    // What the reader's thread goes through.
    static void pass() {
        const std::shared_ptr<State> state = current();
        if (!state) {
            return;
        }
        std::unique_lock lock(state->mutex);
        ++state->held;
        static_cast<void>(state->opened.wait_for(lock, longest_hold, [&state] { return state->open; }));
        --state->held;
    }

private:
    static constexpr std::chrono::seconds longest_hold{4};

    struct State {
        std::mutex mutex;
        std::condition_variable opened;
        bool open = false;
        int held = 0;
    };

    static std::mutex& current_mutex() {
        static std::mutex mutex;
        return mutex;
    }
    static std::shared_ptr<State>& current_state() {
        static std::shared_ptr<State> state;
        return state;
    }
    static std::shared_ptr<State> current() {
        const std::scoped_lock lock(current_mutex());
        return current_state();
    }
    static void set_current(std::shared_ptr<State> state) {
        const std::scoped_lock lock(current_mutex());
        current_state() = std::move(state);
    }

    std::shared_ptr<State> m_state = std::make_shared<State>();
};
