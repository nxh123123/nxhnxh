#pragma once
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

namespace sv {
class TaskPool {
public:
    TaskPool(unsigned count, unsigned capacity, unsigned maxCount = 0,
             unsigned scaleUpQueue = 0, unsigned idleTimeoutSeconds = 0);
    ~TaskPool();
    bool submit(std::function<void()> task);
    void stop();
private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::queue<std::function<void()>> tasks_;
    std::vector<std::thread> threads_;
    unsigned capacity_;
    const unsigned minCount_;
    const unsigned maxCount_;
    const unsigned scaleUpQueue_;
    const unsigned idleTimeoutSeconds_;
    unsigned live_ = 0;
    unsigned active_ = 0;
    bool stopping_ = false;
    bool spawnLocked(std::shared_ptr<std::promise<void>> started = {});
};
}
