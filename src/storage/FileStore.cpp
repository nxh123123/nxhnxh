#include "storage/FileStore.h"
#include "base/Util.h"
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <cerrno>
#include <fstream>
#include <filesystem>
#include <array>
#include <openssl/evp.h>
#include <sys/statvfs.h>
#include <algorithm>
#include <unistd.h>

namespace sv {
namespace {
void syncDirectory(const std::string& path) {
    Fd fd(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (!fd || ::fsync(fd.get())) throw std::runtime_error("directory fsync failed");
}
std::string partDirectory(const std::string& root, std::uint64_t id) {
    return root + "/incoming/" + std::to_string(id) + "/parts";
}
std::string partPath(const std::string& root, std::uint64_t id, std::uint64_t part) {
    return partDirectory(root, id) + "/part-" + std::to_string(part);
}
std::string digestFile(const std::string& path) {
    Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (!fd) throw std::runtime_error("hash file open failed");
    auto context = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1) throw std::runtime_error("SHA256 init failed");
    std::array<unsigned char, 65536> buffer{};
    for (;;) {
        const auto n = ::read(fd.get(), buffer.data(), buffer.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) throw std::runtime_error("hash file read failed");
        if (n == 0) break;
        if (EVP_DigestUpdate(context.get(), buffer.data(), static_cast<std::size_t>(n)) != 1) throw std::runtime_error("SHA256 update failed");
    }
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned length = 0;
    if (EVP_DigestFinal_ex(context.get(), digest, &length) != 1) throw std::runtime_error("SHA256 final failed");
    static const char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(length * 2);
    for (unsigned i = 0; i < length; ++i) { result += hex[digest[i] >> 4]; result += hex[digest[i] & 15]; }
    return result;
}
void writeAll(int fd, const char* data, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        const auto n = ::write(fd, data + offset, size - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("file write failed");
        offset += static_cast<std::size_t>(n);
    }
}
}
Upload::~Upload() {
    // Never leave a failed partial request as a completed part. Locks still live here.
    if (chunk && !part.empty()) ::unlink(part.c_str());
}
void FileStore::requireSpace(std::uint64_t bytes) const {
    struct statvfs info{};
    if (::statvfs(root_.c_str(), &info)) throw std::runtime_error("disk space check failed");
    const auto available = static_cast<std::uint64_t>(info.f_bavail) * info.f_frsize;
    constexpr std::uint64_t reserve = 512ULL * 1024 * 1024;
    if (available < reserve || bytes > available - reserve) throw HttpError(507, "insufficient free disk space");
}
std::shared_ptr<Upload> FileStore::begin(std::uint64_t id, std::uint64_t bytes) {
    requireSpace(bytes);
    auto u = std::make_shared<Upload>();
    u->id = id; u->expected = bytes;
    const auto n = std::to_string(id);
    u->part = root_ + "/incoming/" + n + ".part";
    u->key = "originals/" + n + "/source.bin";
    u->original = root_ + '/' + u->key;
    u->lock = lockUpload(id);
    ensureDir(root_ + "/originals/" + n);
    struct stat st{};
    if (::lstat(u->original.c_str(), &st) == 0) throw HttpError(409, "original exists; use complete");
    if (errno != ENOENT) throw std::runtime_error("original stat failed");
    u->file.reset(::open(u->part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0640));
    if (!u->file) throw std::runtime_error("upload file open failed");
    return u;
}
std::shared_ptr<Upload> FileStore::beginPart(std::uint64_t id, std::uint64_t partNumber, std::uint64_t bytes) {
    if (partNumber == 0) throw HttpError(400, "invalid part number");
    auto u = std::make_shared<Upload>();
    u->id = id; u->partNumber = partNumber; u->expected = bytes; u->chunk = true;
    u->taskLock = lockUpload(id, false);
    requireSpace(bytes);
    ensureDir(root_ + "/incoming/" + std::to_string(id));
    ensureDir(partDirectory(root_, id));
    const auto lockPath = partDirectory(root_, id) + "/part-" + std::to_string(partNumber) + ".lock";
    u->lock.reset(::open(lockPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0640));
    if (!u->lock || ::flock(u->lock.get(), LOCK_EX | LOCK_NB))
        throw HttpError(409, "part already active");
    u->part = partDirectory(root_, id) + "/part-" + std::to_string(partNumber) + ".tmp";
    u->original = partPath(root_, id, partNumber);
    u->file.reset(::open(u->part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0640));
    if (!u->file) throw std::runtime_error("part file open failed");
    return u;
}
Fd FileStore::lockUpload(std::uint64_t id, bool exclusive) {
    Fd lock(::open((root_ + "/incoming/" + std::to_string(id) + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0640));
    if (!lock) throw std::runtime_error("upload lock open failed");
    if (::flock(lock.get(), (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB)) throw HttpError(409, "upload busy; retry later");
    return lock;
}
void FileStore::discardPartial(std::uint64_t id) {
    const auto n = std::to_string(id);
    struct stat st{};
    if (::lstat((root_ + "/originals/" + n + "/source.bin").c_str(), &st) == 0)
        throw HttpError(409, "complete original exists; use complete");
    if (errno != ENOENT) throw std::runtime_error("original stat failed");
    if (::unlink((root_ + "/incoming/" + n + ".part").c_str()) && errno != ENOENT)
        throw std::runtime_error("partial cleanup failed");
    cleanupParts(id);
}
void FileStore::cleanupParts(std::uint64_t id) {
    const auto n = std::to_string(id);
    const auto directory = partDirectory(root_, id);
    std::error_code error;
    if (std::filesystem::exists(directory, error)) {
        for (const auto& entry : std::filesystem::directory_iterator(directory, error)) {
            if (error) throw std::runtime_error("part cleanup scan failed");
            if (entry.is_regular_file(error) || entry.is_symlink(error)) {
                std::filesystem::remove(entry.path(), error);
                if (error) throw std::runtime_error("part cleanup failed");
            }
        }
        std::filesystem::remove(directory, error);
        if (error) throw std::runtime_error("part directory cleanup failed");
    }
    ::unlink((root_ + "/incoming/" + n + ".merge.part").c_str());
    ::rmdir((root_ + "/incoming/" + n).c_str());
    syncDirectory(root_ + "/incoming");
}
void FileStore::write(Upload& u, const std::string& bytes) {
    if (bytes.size() > u.expected - u.written) throw HttpError(400, "body exceeds declared size");
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto n = ::write(u.file.get(), bytes.data() + offset, bytes.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("upload disk write failed");
        offset += static_cast<std::size_t>(n);
    }
    u.written += bytes.size();
}
void FileStore::publish(Upload& u) {
    if (u.written != u.expected) throw HttpError(400, "incomplete upload");
    if (::fdatasync(u.file.get())) throw std::runtime_error("upload fdatasync failed");
    // Both directories must be on the same filesystem. link never overwrites.
    if (::link(u.part.c_str(), u.original.c_str())) throw std::runtime_error("publish original failed");
    syncDirectory(u.original.substr(0, u.original.rfind('/')));
    syncDirectory(root_ + "/originals");
    if (::unlink(u.part.c_str())) throw std::runtime_error("remove upload temporary failed");
    syncDirectory(root_ + "/incoming");
}
std::string FileStore::publishPart(Upload& u) {
    if (!u.chunk || u.written != u.expected) throw HttpError(400, "incomplete part");
    if (::fdatasync(u.file.get())) throw std::runtime_error("part fdatasync failed");
    u.file.reset();
    const auto digest = digestFile(u.part);
    if (digest != u.expectedSha256) throw HttpError(422, "part SHA256 mismatch");
    struct stat prior{};
    if (::lstat(u.original.c_str(), &prior) == 0) {
        if (!S_ISREG(prior.st_mode) || digestFile(u.original) != digest)
            throw HttpError(409, "part already contains different content");
        ::unlink(u.part.c_str());
        return digest;
    }
    if (errno != ENOENT) throw std::runtime_error("part stat failed");
    if (::rename(u.part.c_str(), u.original.c_str())) throw std::runtime_error("publish part failed");
    syncDirectory(partDirectory(root_, u.id));
    syncDirectory(root_ + "/incoming/" + std::to_string(u.id));
    syncDirectory(root_ + "/incoming");
    return digest;
}
bool FileStore::validPart(std::uint64_t id, std::uint64_t part, std::uint64_t bytes, const std::string& hash) const {
    struct stat st{};
    const auto path = partPath(root_, id, part);
    return ::lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0 &&
        static_cast<std::uint64_t>(st.st_size) == bytes && digestFile(path) == hash;
}
void FileStore::removePart(std::uint64_t id, std::uint64_t part) {
    if (::unlink(partPath(root_, id, part).c_str()) && errno != ENOENT)
        throw std::runtime_error("invalid part removal failed");
    if (std::filesystem::exists(partDirectory(root_, id))) syncDirectory(partDirectory(root_, id));
}
std::string FileStore::mergeParts(std::uint64_t id, std::uint64_t expected, std::uint64_t chunkBytes,
                                  const std::vector<std::string>& hashes, const std::string& expectedSha256) {
    const auto partCount = hashes.size();
    if (partCount == 0 || chunkBytes == 0) throw HttpError(400, "invalid upload layout");
    requireSpace(expected);
    const auto n = std::to_string(id);
    const auto merged = root_ + "/incoming/" + n + ".merge.part";
    ensureDir(root_ + "/originals/" + n);
    Fd output(::open(merged.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0640));
    if (!output) throw std::runtime_error("merge file open failed");
    std::array<char, 65536> buffer{};
    std::uint64_t total = 0;
    for (std::uint64_t part = 1; part <= partCount; ++part) {
        const auto remaining = expected - total;
        const auto expectedPart = std::min(chunkBytes, remaining);
        const auto path = partPath(root_, id, part);
        if (!validPart(id, part, expectedPart, hashes.at(part - 1))) throw HttpError(409, "upload part missing or corrupted");
        struct stat st{};
        if (::stat(path.c_str(), &st) || !S_ISREG(st.st_mode) || static_cast<std::uint64_t>(st.st_size) != expectedPart)
            throw HttpError(409, "upload part missing or wrong size");
        Fd input(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (!input) throw std::runtime_error("merge part open failed");
        std::uint64_t partRead = 0;
        while (partRead < expectedPart) {
            const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), expectedPart - partRead));
            const auto got = ::read(input.get(), buffer.data(), want);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) throw std::runtime_error("merge part read failed");
            writeAll(output.get(), buffer.data(), static_cast<std::size_t>(got));
            partRead += static_cast<std::uint64_t>(got); total += static_cast<std::uint64_t>(got);
        }
    }
    if (total != expected || ::fdatasync(output.get())) throw std::runtime_error("merge sync failed");
    output.reset();
    if (digestFile(merged) != expectedSha256) {
        ::unlink(merged.c_str());
        throw HttpError(422, "file SHA256 mismatch; select the original file");
    }
    const auto original = root_ + "/originals/" + n + "/source.bin";
    if (::link(merged.c_str(), original.c_str())) throw std::runtime_error("publish merged original failed");
    syncDirectory(root_ + "/originals/" + n);
    syncDirectory(root_ + "/originals");
    if (::unlink(merged.c_str())) throw std::runtime_error("remove merged temporary failed");
    syncDirectory(root_ + "/incoming");
    return "originals/" + n + "/source.bin";
}
bool FileStore::linkExistingOriginal(std::uint64_t id, const std::string& sourceKey, std::uint64_t expected) {
    if (!safeKey(sourceKey) || sourceKey.rfind("originals/", 0) != 0) return false;
    const auto source = root_ + '/' + sourceKey;
    struct stat st{};
    if (::lstat(source.c_str(), &st) || !S_ISREG(st.st_mode) || st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) != expected) return false;
    const auto n = std::to_string(id);
    ensureDir(root_ + "/originals/" + n);
    const auto target = root_ + "/originals/" + n + "/source.bin";
    if (::link(source.c_str(), target.c_str())) {
        if (errno == EEXIST) throw HttpError(409, "original already exists");
        throw std::runtime_error("link reusable original failed");
    }
    syncDirectory(root_ + "/originals/" + n);
    syncDirectory(root_ + "/originals");
    return true;
}
std::string FileStore::sha256Key(const std::string& key) const {
    if (!safeKey(key)) throw HttpError(400, "invalid source key");
    return digestFile(root_ + '/' + key);
}
std::string FileStore::existingOriginal(std::uint64_t id, std::uint64_t expected) {
    const auto key = "originals/" + std::to_string(id) + "/source.bin";
    Fd fd(::open((root_ + '/' + key).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    struct stat st{};
    if (!fd || ::fstat(fd.get(), &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<std::uint64_t>(st.st_size) != expected) throw HttpError(409, "complete original not available");
    return key;
}
void FileStore::setCategory(std::uint64_t id, const std::string& value) {
    if (value != "life" && value != "knowledge" && value != "entertainment" && value != "game")
        throw HttpError(400, "invalid category");
    ensureDir(root_ + "/metadata");
    const auto path = root_ + "/metadata/" + std::to_string(id) + ".category";
    Fd file(::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0640));
    if (!file) throw std::runtime_error("category metadata open failed");
    const auto written = ::write(file.get(), value.data(), value.size());
    if (written != static_cast<ssize_t>(value.size()) || ::fdatasync(file.get()))
        throw std::runtime_error("category metadata write failed");
    syncDirectory(root_ + "/metadata");
}
std::string FileStore::category(std::uint64_t id) const {
    std::ifstream file(root_ + "/metadata/" + std::to_string(id) + ".category");
    std::string value;
    if (file) std::getline(file, value);
    if (value == "knowledge" || value == "entertainment" || value == "game") return value;
    return "life";
}
void FileStore::removeCategory(std::uint64_t id) {
    if (::unlink((root_ + "/metadata/" + std::to_string(id) + ".category").c_str()) && errno != ENOENT)
        throw std::runtime_error("category metadata cleanup failed");
}
void FileStore::removeVideo(std::uint64_t id) {
    const auto n = std::to_string(id);
    std::error_code error;
    const std::vector<std::string> directories = {
        root_ + "/originals/" + n,
        root_ + "/published/" + n,
        partDirectory(root_, id)
    };
    for (const auto& directory : directories) {
        std::filesystem::remove_all(directory, error);
        if (error) throw std::runtime_error("video media cleanup failed");
    }
    const std::vector<std::string> files = {
        root_ + "/metadata/" + n + ".category",
        root_ + "/incoming/" + n + ".part",
        root_ + "/incoming/" + n + ".merge.part"
    };
    for (const auto& file : files) {
        if (::unlink(file.c_str()) && errno != ENOENT)
            throw std::runtime_error("video temporary cleanup failed");
    }
    const auto logRoot = root_ + "/logs";
    if (std::filesystem::exists(logRoot, error)) {
        for (const auto& entry : std::filesystem::directory_iterator(logRoot, error)) {
            if (error) throw std::runtime_error("video log cleanup scan failed");
            if (entry.path().filename().string().rfind(n + "-", 0) == 0)
                std::filesystem::remove(entry.path(), error);
            if (error) throw std::runtime_error("video log cleanup failed");
        }
    }
    syncDirectory(root_ + "/originals");
    syncDirectory(root_ + "/published");
    syncDirectory(root_ + "/metadata");
    syncDirectory(root_ + "/incoming");
    syncDirectory(root_ + "/logs");
}
std::shared_ptr<OpenFile> FileStore::openPublished(const std::string& key) {
    if (!safeKey(key)) throw HttpError(400, "invalid media path");
    Fd directory(::open((root_ + "/published").c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (!directory) throw std::runtime_error("published root unavailable");
    std::size_t start = 0;
    for (;;) {
        const auto slash = key.find('/', start);
        const auto part = key.substr(start, slash == key.npos ? key.npos : slash - start);
        if (slash == key.npos) {
            auto result = std::make_shared<OpenFile>();
            result->fd.reset(::openat(directory.get(), part.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
            struct stat st{};
            if (!result->fd || ::fstat(result->fd.get(), &st) || !S_ISREG(st.st_mode) || st.st_size < 0)
                throw HttpError(404, "media not found");
            result->size = static_cast<std::uint64_t>(st.st_size);
            return result;
        }
        Fd next(::openat(directory.get(), part.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (!next) throw HttpError(404, "media not found");
        directory = std::move(next);
        start = slash + 1;
    }
}
}
