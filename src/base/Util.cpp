#include "base/Util.h"
#include <limits>
#include <cerrno>
#include <sys/stat.h>

namespace sv {
std::string trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == text.npos) return {};
    return std::string(text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1));
}
std::string lower(std::string text) {
    for (char& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
}
bool decimal(std::string_view text, std::uint64_t& value) {
    if (text.empty()) return false;
    std::uint64_t result = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        const unsigned digit = static_cast<unsigned>(c - '0');
        if (result > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) return false;
        result = result * 10 + digit;
    }
    value = result;
    return true;
}
bool safeKey(std::string_view text) {
    if (text.empty() || text.size() > 1024 || text.front() == '/' || text.back() == '/') return false;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '/') {
            const auto part = text.substr(start, i - start);
            if (part.empty() || part == "." || part == "..") return false;
            start = i + 1;
        } else {
            const char c = text[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return false;
        }
    }
    return true;
}
void ensureDir(const std::string& path) {
    if (path.empty() || path[0] != '/' || path.find("..") != path.npos)
        throw std::runtime_error("absolute dedicated directory required");
    for (std::size_t i = 1; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != '/') continue;
        const auto part = path.substr(0, i);
        if (::mkdir(part.c_str(), 0750) < 0 && errno != EEXIST)
            throw std::runtime_error("mkdir failed: " + part);
        struct stat st{};
        if (::lstat(part.c_str(), &st) < 0 || !S_ISDIR(st.st_mode))
            throw std::runtime_error("not a real directory: " + part);
    }
}
}
