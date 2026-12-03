#include "net/Mailbox.h"
#include <sys/eventfd.h>
#include <cerrno>
#include <stdexcept>

namespace sv {
Mailbox::Mailbox() : event_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
    if (!event_) throw std::runtime_error("eventfd failed");
}
void Mailbox::post(std::function<void()> callback) {
    { std::lock_guard<std::mutex> lock(mutex_); callbacks_.push(std::move(callback)); }
    std::uint64_t one = 1;
    while (::write(event_.get(), &one, sizeof(one)) < 0 && errno == EINTR) {}
    // EAGAIN means a notification is already pending; the callback is still queued.
}
void Mailbox::drain() {
    std::uint64_t count;
    while (::read(event_.get(), &count, sizeof(count)) < 0 && errno == EINTR) {}
    std::queue<std::function<void()>> local;
    { std::lock_guard<std::mutex> lock(mutex_); callbacks_.swap(local); }
    while (!local.empty()) { auto callback = std::move(local.front()); local.pop(); callback(); }
}
}
