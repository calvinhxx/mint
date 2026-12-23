#include "platform/child_process.h"
#include "support/check.h"

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <pthread.h>

namespace {
volatile std::sig_atomic_t signalled = 0;
void handler(int) { signalled = 1; }

using mint::test::check;

bool nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    check(fd > 2 && flags >= 0 && ::fcntl(fd, F_GETFD) == FD_CLOEXEC);
    return (flags & O_NONBLOCK) != 0;
}
} // namespace（匿名命名空间）

int main() {
    using mint::platform::Pipe;
    Pipe output;
    check(nonblocking(output.reader) && !nonblocking(output.writer));
    Pipe input(Pipe::Direction::ToChild);
    check(!nonblocking(input.reader) && nonblocking(input.writer));
    input.close_reader();
    const auto previous = std::signal(SIGPIPE, handler);
    check(previous != SIG_ERR);
    check(input.write("x") == -1 && errno == EPIPE && !signalled);

    // A signal pending before the write belongs to the host.
    // 写入前已有的待处理信号归宿主所有。
    sigset_t blocked{}, old{}, pending{};
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    check(::pthread_sigmask(SIG_BLOCK, &blocked, &old) == 0);
    check(::raise(SIGPIPE) == 0);
    check(input.write("x") == -1 && errno == EPIPE);
    check(::sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1);
    check(::pthread_sigmask(SIG_UNBLOCK, &blocked, nullptr) == 0);
    check(signalled == 1);
    check(::pthread_sigmask(SIG_SETMASK, &old, nullptr) == 0);
    check(std::signal(SIGPIPE, previous) == handler);
}
