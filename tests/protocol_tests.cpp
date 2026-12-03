#include "http/Http.h"
#include "base/Util.h"
#include "base/RetryPolicy.h"
#include <functional>
#include <iostream>
#include <stdexcept>

namespace {
void check(bool ok) { if (!ok) throw std::runtime_error("check failed"); }
void rejects(int status, const std::function<void()>& f) {
    try { f(); } catch (const sv::HttpError& e) { check(e.status == status); return; }
    throw std::runtime_error("request unexpectedly accepted");
}
void parseBad(const std::string& text, int status) {
    rejects(status, [&] { sv::HeaderParser parser; parser.feed(text.data(), text.size()); });
}
}
int main() {
    check(sv::canRetry(true,1,3) && sv::canRetry(true,2,3));
    check(!sv::canRetry(true,3,3) && !sv::canRetry(false,1,3));
    check(sv::retryDelay(1,5) == 5 && sv::retryDelay(2,5) == 10 && sv::retryDelay(20,5) == 300);
    std::uint64_t n = 7;
    check(sv::decimal("18446744073709551615", n) && n == UINT64_MAX);
    check(!sv::decimal("18446744073709551616", n) && n == UINT64_MAX);
    check(!sv::decimal("-1", n) && !sv::decimal("1x", n) && !sv::decimal("", n));
    check(sv::safeKey("12/v3/720p/seg_000001.ts"));
    for (const auto* key : {"../x","/a","a//b","a/../b","a/%2e%2e","a\\b","a/"}) check(!sv::safeKey(key));
    const std::string request = "PUT /api/videos/1/upload HTTP/1.1\r\nHost: test\r\nContent-Length: 4\r\n\r\nDATA";
    for (std::size_t split = 0; split < request.size() - 4; ++split) {
        sv::HeaderParser parser;
        const auto first = parser.feed(request.data(), split);
        check(!first);
        auto parsed = parser.feed(request.data() + split, request.size() - split);
        check(parsed && parsed->request.length == 4 && parsed->prefix == "DATA");
    }
    parseBad("GET / HTTP/1.1\r\n\r\n", 400);
    parseBad("GET / HTTP/1.1\r\nHost: x\r\nHost: y\r\n\r\n", 400);
    parseBad("GET / HTTP/1.1\r\nHost: x\r\nContent-Length: 18446744073709551616\r\n\r\n", 400);
    parseBad("PUT / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n", 501);
    parseBad("PUT / HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\n\r\n", 417);
    parseBad("GET / HTTP/1.1\r\nHost: x\r\n\r\nextra", 400);
    parseBad(std::string(16385, 'a'), 431);
    {
        sv::HeaderParser parser;
        const std::string wire = "GET /healthz HTTP/1.1\r\nHost: x\r\nConnection: keep-alive, CLOSE\r\n\r\n";
        check(!parser.feed(wire.data(),wire.size())->request.keepAlive);
        sv::HeaderParser persistent;
        const std::string plain = "GET /healthz HTTP/1.1\r\nHost: x\r\n\r\n";
        check(persistent.feed(plain.data(),plain.size())->request.keepAlive);
        sv::Response response; response.keepAlive = true;
        check(response.wireHeader().find("Connection: keep-alive\r\n") != std::string::npos);
    }
    auto a = sv::parseRange("bytes=2-5", 10); check(a.offset == 2 && a.length == 4);
    a = sv::parseRange("bytes=-3", 10); check(a.offset == 7 && a.length == 3);
    a = sv::parseRange("bytes=5-", 10); check(a.offset == 5 && a.length == 5);
    a = sv::parseRange("bytes=0-999", 10); check(a.offset == 0 && a.length == 10);
    a = sv::parseRange("bytes=-99", 10); check(a.offset == 0 && a.length == 10);
    for (const auto* value : {"bytes=10-","bytes=4-2","bytes=-0","bytes=1-2,4-5","bytes=1-a","items=0-1"})
        rejects(416, [&] { sv::parseRange(value, 10); });
    rejects(416, [&] { sv::parseRange("bytes=0-0", 0); });
    auto response = sv::errorResponse(400, "quote\" line\n");
    check(response.body == "{\"error\":\"quote\\\" line\\u000a\"}");
    response.head = true;
    check(response.wireHeader().find("Content-Length: " + std::to_string(response.body.size())) != std::string::npos);
    std::cout << "protocol tests passed\n";
}
