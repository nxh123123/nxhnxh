#include "net/EpollServer.h"
#include "base/Util.h"
#include <sys/epoll.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <algorithm>
#include <cerrno>
#include <iostream>
#include <vector>

namespace sv {
EpollServer::EpollServer(const Config& c, VideoService& s)
    : config_(c), service_(s), epoll_(::epoll_create1(EPOLL_CLOEXEC)),
      listener_(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)),
      pool_(c.threads, c.queueCapacity, c.maxThreads, c.scaleUpQueue,
            c.scaleDownIdleSeconds), mediaPool_(c.mediaThreads,c.mediaQueue),
      uploadPool_(2, 8), uploadWritePool_(2, 128) {
    if (!epoll_ || !listener_) throw std::runtime_error("create epoll/listener failed");
    int one = 1;
    ::setsockopt(listener_.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET; address.sin_port = htons(static_cast<std::uint16_t>(c.port));
    if (::inet_pton(AF_INET, c.listenAddress.c_str(), &address.sin_addr) != 1 ||
        ::bind(listener_.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) ||
        ::listen(listener_.get(), 256)) throw std::runtime_error("bind/listen failed");
    epoll_event event{};
    event.events = EPOLLIN; event.data.u64 = 0;
    if (::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, listener_.get(), &event)) throw std::runtime_error("epoll add listener");
    event.data.u64 = 1;
    if (::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, mailbox_.fd(), &event)) throw std::runtime_error("epoll add mailbox");
}
EpollServer::~EpollServer() {
    pool_.stop();
    mediaPool_.stop();
    uploadPool_.stop();
    uploadWritePool_.stop();
}
void EpollServer::arm(std::uint64_t id, std::uint32_t events) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) return;
    epoll_event event{}; event.data.u64 = id; event.events = events;
    if (::epoll_ctl(epoll_.get(), EPOLL_CTL_MOD, it->second.socket.get(), &event)) close(id);
}
void EpollServer::close(std::uint64_t id) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) return;
    ::epoll_ctl(epoll_.get(), EPOLL_CTL_DEL, it->second.socket.get(), nullptr);
    connections_.erase(it);
}
void EpollServer::acceptSome() {
    for (unsigned i = 0; i < 64; ++i) {
        Fd socket(::accept4(listener_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
        if (!socket) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) std::cerr << "accept errno=" << errno << '\n';
            return;
        }
        if (connections_.size() >= config_.maxConnections) continue;
        const auto id = nextId_++;
        Connection connection; connection.socket = std::move(socket);
        epoll_event event{}; event.data.u64 = id; event.events = EPOLLIN | EPOLLRDHUP;
        if (::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, connection.socket.get(), &event)) continue;
        connections_.emplace(id, std::move(connection));
    }
}
void EpollServer::respond(std::uint64_t id, Response response) {
    auto it = connections_.find(id);
    if (it == connections_.end()) return;
    auto& c = it->second;
    response.head = response.head || c.request.method == "HEAD";
    response.keepAlive = response.status < 400 && c.request.keepAlive && !c.peerEof &&
        c.received == c.request.length && c.requests + 1 < config_.maxRequests;
    c.response = std::move(response);
    c.upload.reset();
    c.output = c.response.wireHeader();
    if (!c.response.file && !c.response.head) c.output += c.response.body;
    c.sent = 0; c.filePosition = c.response.offset; c.fileRemaining = c.response.length;
    c.stage = Stage::Send;
    arm(id, EPOLLOUT);
}
void EpollServer::finishResponse(std::uint64_t id) {
    auto it = connections_.find(id);
    if (it == connections_.end()) return;
    if (!it->second.response.keepAlive) { close(id); return; }
    Connection next;
    next.socket = std::move(it->second.socket);
    next.requests = it->second.requests + 1;
    next.stage = Stage::Idle;
    connections_.erase(it); // Socket remains open, but callbacks cannot match the old request ID.
    const auto nextId = nextId_++;
    connections_.emplace(nextId,std::move(next));
    arm(nextId,EPOLLIN | EPOLLRDHUP);
}
void EpollServer::control(std::uint64_t id) {
    auto it = connections_.find(id);
    if (it == connections_.end()) return;
    it->second.stage = Stage::Wait;
    const auto request = it->second.request;
    arm(id,0);
    const bool uploadWork = (request.method == "POST" && request.path == "/api/videos") ||
        request.path.find("/complete") != request.path.npos || request.path.find("/upload-status") != request.path.npos;
    async(id, uploadWork ? uploadPool_ : pool_, [this,id,request] {
        auto response = service_.handle(request);
        mailbox_.post([this,id,response = std::move(response)]() mutable { respond(id,std::move(response)); });
    });
}
void EpollServer::async(std::uint64_t id, TaskPool& targetPool, std::function<void()> work, bool started) {
    if (!targetPool.submit([this, id, started, work = std::move(work)] {
        try { work(); }
        catch (const HttpError& e) {
            if (started) { mailbox_.post([this,id] { close(id); }); return; }
            auto response = errorResponse(e.status, e.what());
            mailbox_.post([this,id,response = std::move(response)]() mutable { respond(id, std::move(response)); });
        } catch (const std::exception& e) {
            std::cerr << "request failed: " << e.what() << '\n';
            if (started) { mailbox_.post([this,id] { close(id); }); return; }
            auto response = errorResponse(500, "server operation failed; inspect server log");
            mailbox_.post([this,id,response = std::move(response)]() mutable { respond(id, std::move(response)); });
        }
    })) {
        if (started) close(id);
        else respond(id, errorResponse(503, "task queue full; retry later"));
    }
}
void EpollServer::writeChunk(std::uint64_t id, std::string bytes) {
    auto it = connections_.find(id);
    if (it == connections_.end()) return;
    it->second.stage = Stage::Wait;
    auto upload = it->second.upload;
    arm(id, 0);
    async(id, uploadWritePool_, [this,id,upload,bytes = std::move(bytes)] {
        auto response = service_.writeUpload(upload, bytes);
        mailbox_.post([this,id,response = std::move(response)]() mutable {
            if (response) { respond(id, std::move(*response)); return; }
            auto found = connections_.find(id);
            if (found == connections_.end()) return;
            found->second.stage = Stage::Body; arm(id, EPOLLIN | EPOLLRDHUP);
        });
    });
}
void EpollServer::read(std::uint64_t id) {
    auto it = connections_.find(id);
    if (it == connections_.end()) return;
    auto& c = it->second;
    char buffer[16384];
    for (unsigned budget = 0; budget < 4; ++budget) {
        if (c.stage != Stage::Idle && c.stage != Stage::Headers && c.stage != Stage::Body && c.stage != Stage::ControlBody) return;
        const auto capacity = (c.stage == Stage::Headers || c.stage == Stage::Idle) ? sizeof(buffer) :
            static_cast<std::size_t>(std::min<std::uint64_t>(sizeof(buffer), c.request.length - c.received));
        const auto n = ::recv(c.socket.get(), buffer, capacity, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) { close(id); return; }
        c.last = Clock::now();
        if (c.stage == Stage::Idle) { c.stage = Stage::Headers; c.born = c.last; }
        if (c.stage == Stage::ControlBody) {
            c.received += static_cast<std::uint64_t>(n);
            c.request.body.append(buffer,static_cast<std::size_t>(n));
            if (c.received == c.request.length) { control(id); return; }
            continue;
        }
        if (c.stage == Stage::Body) {
            c.received += static_cast<std::uint64_t>(n);
            writeChunk(id, std::string(buffer, static_cast<std::size_t>(n))); return;
        }
        auto parsed = c.parser.feed(buffer, static_cast<std::size_t>(n));
        if (!parsed) continue;
        c.request = std::move(parsed->request); c.prefix = std::move(parsed->prefix);
        c.received = c.prefix.size(); c.stage = Stage::Wait;
        const auto request = c.request;
        arm(id, 0);
        if (VideoService::isUpload(request) || VideoService::isChunkUpload(request)) {
            async(id, uploadWritePool_, [this,id,request] {
                auto upload = VideoService::isUpload(request) ?
                    service_.beginUpload(request) : service_.beginChunkUpload(request);
                mailbox_.post([this,id,upload] {
                    auto found = connections_.find(id);
                    if (found == connections_.end()) return;
                    auto& connection = found->second;
                    connection.upload = upload;
                    if (!connection.prefix.empty()) {
                        writeChunk(id, std::move(connection.prefix));
                    } else { connection.stage = Stage::Body; arm(id, EPOLLIN | EPOLLRDHUP); }
                });
            });
        } else {
            if (request.length > 8192) throw HttpError(413,"control body exceeds 8 KiB");
            c.request.body = std::move(c.prefix);
            if (c.received == c.request.length) control(id);
            else { c.stage = Stage::ControlBody; arm(id,EPOLLIN | EPOLLRDHUP); }
        }
        return;
    }
}
void EpollServer::readFile(std::uint64_t id) {
    auto it = connections_.find(id);
    if (it == connections_.end()) return;
    auto& c = it->second;
    auto file = c.response.file;
    const auto position = c.filePosition;
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(65536, c.fileRemaining));
    c.stage = Stage::Wait; arm(id, 0);
    // Headers have already been sent: on a disk error close, never append a second HTTP response.
    async(id, mediaPool_, [this,id,file,position,count] {
        std::string bytes(count, '\0');
        std::size_t got = 0;
        while (got < count) {
            const auto n = ::pread(file->fd.get(), bytes.data() + got, count - got, static_cast<off_t>(position + got));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { mailbox_.post([this,id] { close(id); }); return; }
            got += static_cast<std::size_t>(n);
        }
        mailbox_.post([this,id,bytes = std::move(bytes)]() mutable {
            auto found = connections_.find(id);
            if (found == connections_.end()) return;
            auto& connection = found->second;
            connection.filePosition += bytes.size(); connection.fileRemaining -= bytes.size();
            connection.output = std::move(bytes); connection.sent = 0;
            connection.stage = Stage::Send; arm(id, EPOLLOUT);
        });
    }, true);
}
void EpollServer::send(std::uint64_t id) {
    auto it = connections_.find(id);
    if (it == connections_.end()) return;
    auto& c = it->second;
    unsigned budget = 0;
    while (c.sent < c.output.size() && budget < 8) {
        const auto n = ::send(c.socket.get(), c.output.data() + c.sent, c.output.size() - c.sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) { close(id); return; }
        c.sent += static_cast<std::size_t>(n); c.last = Clock::now(); ++budget;
    }
    if (c.sent != c.output.size()) return;
    if (!c.response.file || c.response.head || c.fileRemaining == 0) finishResponse(id);
    else readFile(id);
}
void EpollServer::run(const volatile std::sig_atomic_t& stop) {
    epoll_event events[128];
    while (!stop) {
        const int n = ::epoll_wait(epoll_.get(), events, 128, 1000);
        if (n < 0) { if (errno == EINTR) continue; throw std::runtime_error("epoll_wait failed"); }
        for (int i = 0; i < n; ++i) {
            const auto id = events[i].data.u64; const auto bits = events[i].events;
            if (id == 0) { acceptSome(); continue; }
            if (id == 1) { mailbox_.drain(); continue; }
            auto it = connections_.find(id);
            if (it == connections_.end()) continue;
            if (bits & (EPOLLERR | EPOLLHUP)) { close(id); continue; }
            if (bits & EPOLLRDHUP) it->second.peerEof = true;
            try {
                if ((bits & (EPOLLIN | EPOLLRDHUP)) &&
                    (it->second.stage == Stage::Idle || it->second.stage == Stage::Headers ||
                     it->second.stage == Stage::ControlBody || it->second.stage == Stage::Body)) read(id);
                it = connections_.find(id);
                if (it != connections_.end() && (bits & EPOLLOUT) && it->second.stage == Stage::Send) send(id);
            } catch (const HttpError& e) { respond(id, errorResponse(e.status, e.what())); }
            catch (const std::exception& e) { std::cerr << e.what() << '\n'; close(id); }
        }
        const auto now = Clock::now();
        if (!expiryRunning_ && now - lastExpiry_ >= std::chrono::minutes(1)) {
            expiryRunning_ = true; lastExpiry_ = now;
            if (!uploadPool_.submit([this] {
                try { service_.expireUploads(); }
                catch (const std::exception& e) { std::cerr << "upload expiry: " << e.what() << '\n'; }
                mailbox_.post([this] { expiryRunning_ = false; });
            })) expiryRunning_ = false;
        }
        std::vector<std::uint64_t> expired;
        for (const auto& pair : connections_) {
            const auto& c = pair.second;
            if ((c.stage == Stage::Idle && now - c.last > std::chrono::seconds(config_.keepAliveTimeout)) ||
                (c.stage == Stage::Headers && now - c.born > std::chrono::seconds(config_.headerTimeout)) ||
                now - c.last > std::chrono::seconds(c.stage == Stage::Wait ? 1800 : config_.idleTimeout)) expired.push_back(pair.first);
        }
        for (auto id : expired) close(id);
    }
}
}
