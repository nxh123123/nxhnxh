#include "http/Http.h"
#include "base/Util.h"
#include <algorithm>
#include <sstream>

namespace sv {
std::string Request::header(const std::string& name) const {
    const auto it = headers.find(name);
    return it == headers.end() ? "" : it->second;
}
std::optional<Parsed> HeaderParser::feed(const char* bytes, std::size_t count) {
    buffer_.append(bytes, count);
    const auto end = buffer_.find("\r\n\r\n");
    if (end == buffer_.npos) {
        if (buffer_.size() > 16384) throw HttpError(431, "headers too large");
        return {};
    }
    if (end + 4 > 16384) throw HttpError(431, "headers too large");
    const auto lineEnd = buffer_.find("\r\n");
    const auto line = buffer_.substr(0, lineEnd);
    const auto a = line.find(' '), b = line.find(' ', a == line.npos ? 0 : a + 1);
    if (a == line.npos || b == line.npos || line.find(' ', b + 1) != line.npos || line.substr(b + 1) != "HTTP/1.1")
        throw HttpError(400, "invalid request line");
    Parsed parsed;
    auto& r = parsed.request;
    r.method = line.substr(0, a); r.path = line.substr(a + 1, b - a - 1);
    if (r.method.empty() || r.path.empty() || r.path[0] != '/' || r.path.size() > 2048)
        throw HttpError(400, "invalid request target");
    for (char c : r.method) if (c < 'A' || c > 'Z') throw HttpError(400, "invalid method");
    for (unsigned char c : r.path) if (c < 33 || c > 126 || c == '#') throw HttpError(400, "invalid target character");
    auto pos = lineEnd + 2;
    while (pos < end) {
        const auto next = buffer_.find("\r\n", pos);
        const auto h = buffer_.substr(pos, next - pos);
        const auto colon = h.find(':');
        if (colon == h.npos || colon == 0) throw HttpError(400, "invalid header");
        auto name = lower(h.substr(0, colon));
        for (char c : name)
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
                throw HttpError(400, "unsupported header name");
        const auto value = trim(h.substr(colon + 1));
        for (unsigned char c : value) if (c < 32 || c == 127) throw HttpError(400, "invalid header value");
        if (!r.headers.emplace(name, value).second) throw HttpError(400, "duplicate header");
        pos = next + 2;
    }
    if (r.header("host").empty()) throw HttpError(400, "Host required");
    std::istringstream connection(lower(r.header("connection")));
    for (std::string token; std::getline(connection,token,',');)
        if (trim(token) == "close") r.keepAlive = false;
    if (r.headers.count("transfer-encoding")) throw HttpError(501, "chunked requests unsupported");
    if (r.headers.count("expect")) throw HttpError(417, "Expect unsupported; disable 100-continue");
    if (r.headers.count("content-length") && !decimal(r.header("content-length"), r.length))
        throw HttpError(400, "invalid Content-Length");
    parsed.prefix = buffer_.substr(end + 4);
    if (parsed.prefix.size() > r.length) throw HttpError(400, "extra body or pipelining unsupported");
    buffer_.clear();
    return parsed;
}
ByteRange parseRange(const std::string& value, std::uint64_t size) {
    if (value.empty()) return {0, size};
    if (value.rfind("bytes=", 0) != 0 || value.find(',') != value.npos || size == 0)
        throw HttpError(416, "unsatisfiable range");
    const auto text = value.substr(6);
    const auto dash = text.find('-');
    if (dash == text.npos) throw HttpError(416, "invalid range");
    std::uint64_t first = 0, last = 0;
    if (dash == 0) {
        if (!decimal(text.substr(1), last) || last == 0) throw HttpError(416, "invalid suffix range");
        last = std::min(last, size);
        return {size - last, last};
    }
    if (!decimal(text.substr(0, dash), first) || first >= size) throw HttpError(416, "range starts beyond file");
    if (dash + 1 == text.size()) return {first, size - first};
    if (!decimal(text.substr(dash + 1), last) || last < first) throw HttpError(416, "invalid range end");
    last = std::min(last, size - 1);
    return {first, last - first + 1};
}
Response errorResponse(int status, const std::string& message) {
    Response response;
    response.status = status;
    response.body = "{\"error\":\"";
    const char hex[] = "0123456789abcdef";
    for (unsigned char c : message) {
        if (c == '"' || c == '\\') { response.body += '\\'; response.body += static_cast<char>(c); }
        else if (c < 32) { response.body += "\\u00"; response.body += hex[c >> 4]; response.body += hex[c & 15]; }
        else response.body += static_cast<char>(c);
    }
    response.body += "\"}";
    return response;
}
std::string Response::wireHeader() const {
    static const std::map<int,std::string> reasons = {
        {200,"OK"},{201,"Created"},{202,"Accepted"},{206,"Partial Content"},
        {400,"Bad Request"},{401,"Unauthorized"},{403,"Forbidden"},{404,"Not Found"},{405,"Method Not Allowed"},{409,"Conflict"},
        {411,"Length Required"},{413,"Content Too Large"},{416,"Range Not Satisfiable"},
        {417,"Expectation Failed"},{422,"Unprocessable Content"},{431,"Request Header Fields Too Large"},
        {500,"Internal Server Error"},{501,"Not Implemented"},{503,"Service Unavailable"},{507,"Insufficient Storage"}};
    const auto it = reasons.find(status);
    std::string result = "HTTP/1.1 " + std::to_string(status) + ' ' + (it == reasons.end() ? "Error" : it->second) + "\r\n";
    result += "Content-Type: " + type + "\r\nContent-Length: " + std::to_string(file ? length : body.size());
    result += std::string("\r\nConnection: ") + (keepAlive ? "keep-alive" : "close") + "\r\nX-Content-Type-Options: nosniff\r\n";
    for (const auto& h : headers) result += h.first + ": " + h.second + "\r\n";
    return result + "\r\n";
}
}
