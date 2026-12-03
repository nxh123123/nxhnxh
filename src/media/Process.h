#pragma once
#include <csignal>
#include <string>
#include <vector>
#include <stdexcept>

namespace sv {
struct MediaError : std::runtime_error {
    bool retryable;
    MediaError(const std::string& message, bool retry) : std::runtime_error(message), retryable(retry) {}
};
void runProcess(const std::vector<std::string>& arguments, const std::string& log,
                unsigned timeoutSeconds, const volatile std::sig_atomic_t& stop);
}
