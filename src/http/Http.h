#pragma once
#include "storage/FileStore.h"
#include <map>
#include <optional>
#include <string>

namespace sv {
struct Request {
    std::string method, path;
    std::map<std::string, std::string> headers;
    std::uint64_t length = 0;
    std::string body;
    bool keepAlive = true;
    std::string header(const std::string& name) const;
};
struct Parsed { Request request; std::string prefix; };
class HeaderParser {
public:
    std::optional<Parsed> feed(const char* bytes, std::size_t count);
private:
    std::string buffer_;
};
struct ByteRange { std::uint64_t offset, length; };
ByteRange parseRange(const std::string& value, std::uint64_t size);
struct Response {
    int status = 200;
    std::string type = "application/json", body;
    std::map<std::string, std::string> headers;
    std::shared_ptr<OpenFile> file;
    std::uint64_t offset = 0, length = 0;
    bool head = false;
    bool keepAlive = false;
    std::string wireHeader() const;
};
Response errorResponse(int status, const std::string& message);
}
