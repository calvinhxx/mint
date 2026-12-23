#include "platform/child_process.h"

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <stdexcept>
#include <unistd.h>
#include <utility>

namespace mint::platform {
namespace {

void prepare_descriptor(int& fd) {
    if (fd < 3) {
        const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (moved < 0) throw std::runtime_error("Cannot duplicate pipe descriptor.");
        ::close(fd);
        fd = moved;
    } else if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        throw std::runtime_error("Cannot isolate pipe descriptor.");
    }
}

} // namespace（匿名命名空间）

Pipe::Pipe(Direction direction) {
    int ends[2];
#ifdef __linux__
    if (::pipe2(ends, O_CLOEXEC)) throw std::runtime_error("Cannot create child pipe.");
#else
    if (::pipe(ends)) throw std::runtime_error("Cannot create child pipe.");
#endif
    reader = ends[0];
    writer = ends[1];
    try {
        prepare_descriptor(reader);
        prepare_descriptor(writer);
        const int parent = direction == Direction::ToChild ? writer : reader;
        if (::fcntl(parent, F_SETFL, O_NONBLOCK) < 0)
            throw std::runtime_error("Cannot configure non-blocking child pipe.");
#ifdef F_SETNOSIGPIPE
        if (direction == Direction::ToChild && ::fcntl(writer, F_SETNOSIGPIPE, 1) < 0)
            throw std::runtime_error("Cannot configure child pipe signal handling.");
#endif
    } catch (...) {
        close_reader();
        close_writer();
        throw;
    }
}

Pipe::~Pipe() {
    close_reader();
    close_writer();
}

void Pipe::close_reader() noexcept {
    if (reader >= 0) ::close(std::exchange(reader, -1));
}

void Pipe::close_writer() noexcept {
    if (writer >= 0) ::close(std::exchange(writer, -1));
}

std::ptrdiff_t Pipe::write(std::string_view bytes) const noexcept {
#ifdef F_SETNOSIGPIPE
    return ::write(writer, bytes.data(), bytes.size());
#else
    // Block SIGPIPE on this thread for one write. Preserve signals already pending for the caller.
    // 仅在当前线程写入期间阻塞 SIGPIPE，保留调用方已有的待处理信号。
    sigset_t blocked{}, previous{}, pending{};
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    const int error = ::pthread_sigmask(SIG_BLOCK, &blocked, &previous);
    if (error) {
        errno = error;
        return -1;
    }
    const auto count = ::sigpending(&pending) == 0 ? ::write(writer, bytes.data(), bytes.size()) : -1;
    const int saved = errno;
    if (count < 0 && saved == EPIPE && !sigismember(&pending, SIGPIPE)) {
        const timespec immediate{};
        while (::sigtimedwait(&blocked, nullptr, &immediate) < 0 && errno == EINTR) {}
    }
    ::pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    errno = saved;
    return count;
#endif
}

} // namespace mint::platform（命名空间结束）
