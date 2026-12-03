#include "config/Config.h"
#include "base/Util.h"
#include <fstream>
#include <set>

namespace sv {
Config Config::load(const std::string& path) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("cannot read configuration");
    Config c;
    std::set<std::string> seen;
    for (std::string line; std::getline(file, line);) {
        line = trim(line);
        if (line.empty() || line.front() == '#') continue;
        const auto equal = line.find('=');
        if (equal == line.npos) throw std::runtime_error("configuration requires key=value");
        const auto key = trim(line.substr(0, equal)), value = trim(line.substr(equal + 1));
        if (!seen.insert(key).second) throw std::runtime_error("duplicate key: " + key);
        if (key == "listen_addr") c.listenAddress = value;
        else if (key == "public_base_url") c.publicBaseUrl = value;
        else if (key == "data_root") c.dataRoot = value;
        else if (key == "mysql_host") c.mysqlHost = value;
        else if (key == "mysql_user") c.mysqlUser = value;
        else if (key == "mysql_password") c.mysqlPassword = value;
        else if (key == "mysql_database") c.mysqlDatabase = value;
        else if (key == "ffmpeg_path") c.ffmpeg = value;
        else if (key == "ffprobe_path") c.ffprobe = value;
        else {
            std::uint64_t n = 0;
            if (!decimal(value, n) || n == 0) throw std::runtime_error("bad number: " + key);
            auto bounded = [&](std::uint64_t max) {
                if (n > max) throw std::runtime_error("number too large: " + key);
                return static_cast<unsigned>(n);
            };
            if (key == "listen_port") c.port = bounded(65535);
            else if (key == "mysql_port") c.mysqlPort = bounded(65535);
            else if (key == "mysql_pool_size") c.mysqlPoolSize = bounded(64);
            else if (key == "worker_threads") c.threads = bounded(64);
            else if (key == "worker_max_threads") c.maxThreads = bounded(256);
            else if (key == "worker_scale_up_queue") c.scaleUpQueue = bounded(4096);
            else if (key == "worker_scale_down_idle_sec") c.scaleDownIdleSeconds = bounded(3600);
            else if (key == "queue_capacity") c.queueCapacity = bounded(4096);
            else if (key == "max_connections") c.maxConnections = bounded(8192);
            else if (key == "header_timeout_sec") c.headerTimeout = bounded(600);
            else if (key == "idle_timeout_sec") c.idleTimeout = bounded(3600);
            else if (key == "keepalive_timeout_sec") c.keepAliveTimeout = bounded(300);
            else if (key == "max_requests_per_connection") c.maxRequests = bounded(10000);
            else if (key == "media_threads") c.mediaThreads = bounded(32);
            else if (key == "media_queue_capacity") c.mediaQueue = bounded(4096);
            else if (key == "retry_max_attempts") c.retryAttempts = bounded(10);
            else if (key == "retry_base_seconds") c.retryBaseSeconds = bounded(300);
            else if (key == "session_seconds") c.sessionSeconds = bounded(604800);
            else if (key == "access_token_seconds") c.accessSeconds = bounded(3600);
            else if (key == "playback_seconds") c.playbackSeconds = bounded(86400);
            else if (key == "user_quota_bytes") {
                if (n > 1099511627776ULL) throw std::runtime_error("quota exceeds 1 TiB");
                c.userQuotaBytes = n;
            }
            else if (key == "max_upload_bytes") {
                if (n > 16ULL * 1024 * 1024 * 1024) throw std::runtime_error("upload limit too large");
                c.maxUploadBytes = n;
            } else if (key == "upload_chunk_bytes") {
                if (n < 1024ULL * 1024 || n > 64ULL * 1024 * 1024) throw std::runtime_error("chunk size must be 1..64 MiB");
                c.uploadChunkBytes = n;
            } else throw std::runtime_error("unknown key: " + key);
        }
    }
    while (!c.dataRoot.empty() && c.dataRoot.back() == '/') c.dataRoot.pop_back();
    while (!c.publicBaseUrl.empty() && c.publicBaseUrl.back() == '/') c.publicBaseUrl.pop_back();
    if (c.dataRoot.size() < 2 || c.dataRoot.front() != '/' || c.dataRoot.find("..") != c.dataRoot.npos)
        throw std::runtime_error("invalid data_root");
    if (c.publicBaseUrl.rfind("http://", 0) != 0 || c.publicBaseUrl.size() < 8 ||
        c.publicBaseUrl.find('/', 7) != c.publicBaseUrl.npos ||
        c.publicBaseUrl.find_first_of(" \t\r\n?#") != c.publicBaseUrl.npos)
        throw std::runtime_error("public_base_url requires http://host:port without a path");
    if (c.maxThreads < c.threads) throw std::runtime_error("worker_max_threads below worker_threads");
    return c;
}
void Config::createLayout() const {
    for (const char* name : {"incoming", "originals", "staging", "published", "logs"})
        ensureDir(dataRoot + '/' + name);
}
}
