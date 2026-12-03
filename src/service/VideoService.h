#pragma once
#include "db/Repository.h"
#include "http/Http.h"
#include "security/Auth.h"

namespace sv {
class VideoService {
public:
    VideoService(const Config& config, Repository& repository, FileStore& store, Auth& auth)
        : config_(config), repository_(repository), store_(store), auth_(auth) {}
    static bool isUpload(const Request& request);
    static bool isChunkUpload(const Request& request);
    Response handle(const Request& request);
    std::shared_ptr<Upload> beginUpload(const Request& request);
    std::shared_ptr<Upload> beginChunkUpload(const Request& request);
    std::optional<Response> writeUpload(const std::shared_ptr<Upload>& upload, const std::string& bytes);
    void expireUploads();
private:
    Response feed(std::uint64_t user, const std::string& scheme);
    Rows interestCandidates(std::uint64_t user, std::size_t limit);
    Response complete(std::uint64_t user, std::uint64_t id);
    Response media(const Request& request, const std::string& key);
    Config config_;
    Repository& repository_;
    FileStore& store_;
    Auth& auth_;
};
}
