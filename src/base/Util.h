#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <stdexcept>

namespace sv {
struct HttpError : std::runtime_error {
    int status;
    HttpError(int code, const std::string& message) : std::runtime_error(message), status(code) {}
};
std::string trim(std::string_view text);
std::string lower(std::string text);
bool decimal(std::string_view text, std::uint64_t& value);
bool safeKey(std::string_view text);
void ensureDir(const std::string& path);
}
