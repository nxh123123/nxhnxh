#pragma once
#include "config/Config.h"
#include "db/Repository.h"
#include <csignal>

namespace sv {
class MediaWorker {
public:
    MediaWorker(const Config& c, Repository& repository) : config_(c), repository_(repository) {}
    void run(const volatile std::sig_atomic_t& stop);
private:
    void process(const Job& job, const volatile std::sig_atomic_t& stop);
    Config config_;
    Repository& repository_;
};
}
