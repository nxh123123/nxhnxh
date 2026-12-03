#pragma once
#include "service/VideoService.h"
#include "net/Mailbox.h"
#include "net/TaskPool.h"
#include <chrono>
#include <csignal>
#include <unordered_map>

namespace sv {
class EpollServer {
public:
    EpollServer(const Config& config, VideoService& service);
    ~EpollServer();
    void run(const volatile std::sig_atomic_t& stop);
private:
    enum class Stage { Idle, Headers, ControlBody, Wait, Body, Send };
    using Clock = std::chrono::steady_clock;
    struct Connection {
        Fd socket;
        Stage stage = Stage::Headers;
        HeaderParser parser;
        Request request;
        std::string prefix, output;
        std::size_t sent = 0;
        std::uint64_t received = 0, filePosition = 0, fileRemaining = 0;
        std::shared_ptr<Upload> upload;
        Response response;
        bool peerEof = false;
        unsigned requests = 0;
        Clock::time_point born = Clock::now(), last = born;
    };
    void acceptSome();
    void arm(std::uint64_t id, std::uint32_t events);
    void close(std::uint64_t id);
    void read(std::uint64_t id);
    void send(std::uint64_t id);
    void respond(std::uint64_t id, Response response);
    void finishResponse(std::uint64_t id);
    void control(std::uint64_t id);
    void async(std::uint64_t id, TaskPool& targetPool, std::function<void()> work, bool started = false);
    void writeChunk(std::uint64_t id, std::string bytes);
    void readFile(std::uint64_t id);
    Config config_;
    VideoService& service_;
    Fd epoll_, listener_;
    Mailbox mailbox_;
    TaskPool pool_; // Destroyed/joined before Mailbox.
    TaskPool mediaPool_;
    TaskPool uploadPool_; // Upload control operations, including merging and hashing.
    TaskPool uploadWritePool_; // Upload PUT setup and body writes.
    Clock::time_point lastExpiry_ = Clock::now() - std::chrono::minutes(1);
    bool expiryRunning_ = false;
    std::uint64_t nextId_ = 2;
    std::unordered_map<std::uint64_t, Connection> connections_;
};
}
