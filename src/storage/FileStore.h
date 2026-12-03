#pragma once
#include "base/Fd.h"
#include "config/Config.h"
#include <memory>
#include <string>
#include <vector>

namespace sv {
struct OpenFile { Fd fd; std::uint64_t size; };
struct Upload {
    Fd lock, taskLock, file;
    std::uint64_t id, expected, written = 0;
    std::uint64_t partNumber = 0;
    bool chunk = false;
    std::string part, original, key, expectedSha256;
    ~Upload();
};
class FileStore {
public:
    explicit FileStore(const Config& config) : root_(config.dataRoot) {}
    std::shared_ptr<Upload> begin(std::uint64_t id, std::uint64_t bytes);
    std::shared_ptr<Upload> beginPart(std::uint64_t id, std::uint64_t partNumber, std::uint64_t bytes);
    Fd lockUpload(std::uint64_t id, bool exclusive = true);
    void discardPartial(std::uint64_t id);
    void write(Upload& upload, const std::string& bytes);
    void publish(Upload& upload);
    std::string publishPart(Upload& upload);
    bool validPart(std::uint64_t id, std::uint64_t part, std::uint64_t bytes, const std::string& sha256) const;
    void removePart(std::uint64_t id, std::uint64_t part);
    std::string mergeParts(std::uint64_t id, std::uint64_t expected, std::uint64_t chunkBytes,
                           const std::vector<std::string>& hashes, const std::string& expectedSha256);
    void cleanupParts(std::uint64_t id);
    void requireSpace(std::uint64_t bytes) const;
    bool linkExistingOriginal(std::uint64_t id, const std::string& sourceKey, std::uint64_t expected);
    std::string sha256Key(const std::string& key) const;
    std::string existingOriginal(std::uint64_t id, std::uint64_t expected);
    void setCategory(std::uint64_t id, const std::string& category);
    std::string category(std::uint64_t id) const;
    void removeCategory(std::uint64_t id);
    void removeVideo(std::uint64_t id);
    std::shared_ptr<OpenFile> openPublished(const std::string& key);
private:
    std::string root_;
};
}
