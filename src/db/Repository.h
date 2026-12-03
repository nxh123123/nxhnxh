#pragma once
#include "db/Database.h"
#include <optional>
#include <cstdint>
#include <vector>

namespace sv {
struct Job { std::uint64_t id, video, attempt; std::string original; };
class Repository {
public:
    explicit Repository(Database& db) : db_(db) {}
    std::uint64_t createVideo(std::uint64_t user, const std::string& name, std::uint64_t bytes,
                              const std::string& clientHash, std::uint64_t chunkBytes, const std::string& requestKey = {});
    Row findVideo(std::uint64_t id);
    Row ownedVideo(std::uint64_t user, std::uint64_t id);
    std::vector<Row> listVideos(std::uint64_t user);
    std::vector<Row> listPublicVideos();
    Rows feedCandidates(std::uint64_t limit);
    Rows feedInteractions(std::uint64_t user, std::uint64_t limit);
    Rows feedInterestCandidates(std::uint64_t user);
    Rows feedItemCandidates(std::uint64_t user, std::uint64_t limit);
    Rows feedUserCandidates(std::uint64_t user, std::uint64_t limit);
    void refreshSimilarities();
    void setVisibility(std::uint64_t user, std::uint64_t id, bool published);
    void removeVideo(std::uint64_t user, std::uint64_t id);
    Row publicVideo(std::uint64_t id);
    void addLike(std::uint64_t user, std::uint64_t id);
    void removeLike(std::uint64_t user, std::uint64_t id);
    void addFavorite(std::uint64_t user, std::uint64_t id);
    void removeFavorite(std::uint64_t user, std::uint64_t id);
    Row interaction(std::uint64_t user, std::uint64_t id);
    Rows favoriteVideos(std::uint64_t user, std::uint64_t limit);
    void cancel(std::uint64_t user, std::uint64_t id);
    void finishUpload(std::uint64_t id, const std::string& key, const std::string& sha256 = {});
    void recordPart(std::uint64_t id, std::uint64_t part, std::uint64_t bytes, const std::string& sha256);
    Rows uploadParts(std::uint64_t id);
    std::optional<Row> reusableOriginal(std::uint64_t user, const std::string& sha256, std::uint64_t bytes, std::uint64_t excludeId);
    std::optional<Row> createdRequest(std::uint64_t user, const std::string& key);
    Rows expiredUploads();
    void forgetPart(std::uint64_t id, std::uint64_t part);
    void recover(unsigned maxAttempts);
    std::optional<Job> claim();
    void ready(const Job& job, const std::string& manifest, double duration, int width, int height);
    void failed(const Job& job, const std::string& message, bool retryable, unsigned maxAttempts, unsigned baseSeconds);
private:
    Database& db_;
};
}
