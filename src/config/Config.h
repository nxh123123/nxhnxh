#pragma once
#include <cstdint>
#include <string>

namespace sv {
struct Config {
    std::string listenAddress = "0.0.0.0";
    unsigned port = 8080;
    std::string publicBaseUrl;
    std::string dataRoot = "/srv/shortvideo";
    std::string mysqlHost = "127.0.0.1", mysqlUser = "shortvideo", mysqlPassword;
    std::string mysqlDatabase = "shortvideo";
    unsigned mysqlPort = 3306, mysqlPoolSize = 4;
    unsigned threads = 4, maxThreads = 16, scaleUpQueue = 16, scaleDownIdleSeconds = 60;
    unsigned queueCapacity = 256, maxConnections = 512;
    unsigned headerTimeout = 10, idleTimeout = 60;
    unsigned keepAliveTimeout = 15, maxRequests = 100;
    unsigned mediaThreads = 2, mediaQueue = 128;
    unsigned retryAttempts = 3, retryBaseSeconds = 5;
    unsigned sessionSeconds = 86400, accessSeconds = 900, playbackSeconds = 14400;
    std::uint64_t userQuotaBytes = 10737418240ULL;
    std::uint64_t maxUploadBytes = 4294967296ULL;
    std::uint64_t uploadChunkBytes = 8ULL * 1024 * 1024;
    std::string ffmpeg = "/usr/bin/ffmpeg", ffprobe = "/usr/bin/ffprobe";
    static Config load(const std::string& path);
    void createLayout() const;
};
}
