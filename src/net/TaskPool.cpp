#include "net/TaskPool.h"
#include "db/Database.h"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <memory>
#include <stdexcept>

namespace sv {
TaskPool::TaskPool(unsigned count, unsigned capacity, unsigned maxCount,
                   unsigned scaleUpQueue, unsigned idleTimeoutSeconds)
    : capacity_(capacity), minCount_(count),
      maxCount_(maxCount ? std::max(count, maxCount) : count),
      scaleUpQueue_(scaleUpQueue), idleTimeoutSeconds_(idleTimeoutSeconds) {
    try {
        std::vector<std::future<void>> ready;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (unsigned i = 0; i < minCount_; ++i) {
                auto started = std::make_shared<std::promise<void>>();
                ready.push_back(started->get_future());
                if (!spawnLocked(started)) throw std::runtime_error("cannot start task thread");
            }
        }
        for (auto& future : ready) future.get();
    } catch (...) { stop(); throw; }
}

bool TaskPool::spawnLocked(std::shared_ptr<std::promise<void>> started) {
    if (stopping_ || live_ >= maxCount_) return false;
    ++live_;
    try {
        threads_.emplace_back([this, started] {
            bool initialized = false;
            try {
                MysqlThread mysqlThread;
                if (started) started->set_value();
                initialized = true;
                for (;;) {
                    std::function<void()> task;
                    {
                        std::unique_lock<std::mutex> lock(mutex_);
                        bool signaled = true;
                        if (idleTimeoutSeconds_)
                            signaled = cv_.wait_for(lock, std::chrono::seconds(idleTimeoutSeconds_),
                                                    [&] { return stopping_ || !tasks_.empty(); });
                        else
                            cv_.wait(lock, [&] { return stopping_ || !tasks_.empty(); });
                        if (!signaled && tasks_.empty() && live_ > minCount_) break;
                        if (tasks_.empty() && stopping_) break;
                        if (tasks_.empty()) continue;
                        task = std::move(tasks_.front());
                        tasks_.pop();
                        ++active_;
                    }
                    try { task(); }
                    catch (const std::exception& e) { std::cerr << "task escaped: " << e.what() << '\n'; }
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        --active_;
                    }
                }
            } catch (...) {
                if (!initialized && started) started->set_exception(std::current_exception());
                else if (initialized) std::cerr << "worker thread stopped after an unexpected error\n";
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (live_) --live_;
            }
        });
    } catch (...) {
        --live_;
        throw;
    }
    return true;
}

TaskPool::~TaskPool() { stop(); }
bool TaskPool::submit(std::function<void()> task) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stopping_ || tasks_.size() >= capacity_) return false;
    tasks_.push(std::move(task));
    if (live_ < maxCount_ &&
        ((active_ >= live_) || (scaleUpQueue_ && tasks_.size() >= scaleUpQueue_)))
        spawnLocked();
    cv_.notify_one();
    return true;
}
void TaskPool::stop() {
    { std::lock_guard<std::mutex> lock(mutex_); stopping_ = true; }
    cv_.notify_all();
    for (auto& thread : threads_) if (thread.joinable()) thread.join();
}
}
