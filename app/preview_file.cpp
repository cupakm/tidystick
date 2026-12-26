// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "preview_file.h"

#include <QScopeGuard>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tidystick {
namespace {

// Nothing when it cannot be read there; no bytes behind the file's end.
std::optional<std::vector<char>> bytes_at(int file, qint64 offset, qint64 count) {
    std::vector<char> bytes(static_cast<std::size_t>(count));
    const auto read_once = [&] { return ::pread(file, bytes.data(), bytes.size(), offset); };
    ssize_t got = read_once();
    while (got < 0 && errno == EINTR) {
        got = read_once();
    }
    if (got < 0) {
        return std::nullopt;
    }
    bytes.resize(static_cast<std::size_t>(got));
    return bytes;
}

} // namespace

// What the player's threads and the reading one tell each other.
struct PreviewFile::Exchange {
    struct Request {
        qint64 offset = 0;
        qint64 count = 0;
    };

    std::filesystem::path path;
    std::mutex mutex;
    std::condition_variable changed;
    // Known once the file is open, or cannot be opened.
    std::optional<qint64> size;
    std::optional<Request> request;
    // The request before it has been answered; without bytes when the read failed.
    bool answered = false;
    std::optional<std::vector<char>> answer;
    bool let_go = false;

    void serve();
};

void PreviewFile::Exchange::serve() {
    const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC); // NOLINT(cppcoreguidelines-pro-type-vararg): POSIX open
    const auto closed = qScopeGuard([file] {
        if (file >= 0) {
            ::close(file);
        }
    });
    struct stat status{};
    const bool readable = file >= 0 && fstat(file, &status) == 0 && S_ISREG(status.st_mode);
    std::unique_lock lock(mutex);
    size = readable ? status.st_size : 0;
    changed.notify_all();
    while (true) {
        changed.wait(lock, [this] { return let_go || request.has_value(); });
        if (let_go) {
            return;
        }
        const Request asked = std::exchange(request, std::nullopt).value_or(Request{});
        lock.unlock();
        auto bytes = readable ? bytes_at(file, asked.offset, asked.count) : std::nullopt;
        lock.lock();
        answer = std::move(bytes);
        answered = true;
        changed.notify_all();
    }
}

PreviewFile::PreviewFile(std::filesystem::path path, QObject* parent)
    : QIODevice(parent), m_exchange(std::make_shared<Exchange>()) {
    m_exchange->path = std::move(path);
    // The player takes it as open; the thread opens the file itself. Unbuffered, as the player has a buffer of its own.
    setOpenMode(ReadOnly | Unbuffered);
}

PreviewFile::~PreviewFile() {
    let_go();
}

Background::Job PreviewFile::reading() const {
    return [exchange = m_exchange](const std::stop_token&, const Background::Post&) { exchange->serve(); };
}

void PreviewFile::let_go() {
    const std::scoped_lock lock(m_exchange->mutex);
    m_exchange->let_go = true;
    m_exchange->changed.notify_all();
}

qint64 PreviewFile::size() const {
    std::unique_lock lock(m_exchange->mutex);
    m_exchange->changed.wait(lock, [this] { return m_exchange->let_go || m_exchange->size.has_value(); });
    return m_exchange->let_go ? 0 : m_exchange->size.value_or(0);
}

// The player asks from one of its threads at a time.
qint64 PreviewFile::readData(char* data, qint64 size_limit) {
    std::unique_lock lock(m_exchange->mutex);
    m_exchange->answered = false;
    m_exchange->request = {.offset = pos(), .count = size_limit};
    m_exchange->changed.notify_all();
    m_exchange->changed.wait(lock, [this] { return m_exchange->let_go || m_exchange->answered; });
    const std::optional<std::vector<char>> bytes = std::exchange(m_exchange->answer, std::nullopt);
    if (m_exchange->let_go || !bytes) {
        return -1;
    }
    std::ranges::copy(*bytes, data);
    return static_cast<qint64>(bytes->size());
}

qint64 PreviewFile::writeData(const char* /*data*/, qint64 /*size*/) {
    return -1;
}

} // namespace tidystick
