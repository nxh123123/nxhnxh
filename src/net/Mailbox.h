#pragma once
#include "base/Fd.h"
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>

namespace sv {
class Mailbox {
public:
    Mailbox();
    int fd() const { return event_.get(); }
    void post(std::function<void()> callback);
    void drain();
private:
    Fd event_;
    std::mutex mutex_;
    std::queue<std::function<void()>> callbacks_;
};
}
