#include "media/MediaWorker.h"
#include "media/Process.h"
#include "media/HlsPlan.h"
#include "base/Fd.h"
#include "base/Util.h"
#include <nlohmann/json.hpp>
#include <fcntl.h>
#include <sys/file.h>
#include <filesystem>
#include <fstream>
#include <thread>
#include <iostream>
#include <cmath>
#include <algorithm>
#include <sstream>

namespace sv {
namespace fs = std::filesystem;
namespace {
std::string readSmall(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw MediaError("cannot read media output: " + path,true);
    std::string result(1024 * 1024 + 1, '\0');
    file.read(result.data(), static_cast<std::streamsize>(result.size()));
    result.resize(static_cast<std::size_t>(file.gcount()));
    if (result.size() > 1024 * 1024) throw std::runtime_error("media metadata too large");
    return result;
}
std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> result;
    std::istringstream input(text);
    for (std::string line; std::getline(input, line);) if (!trim(line).empty()) result.push_back(trim(line));
    return result;
}
void validate(const std::string& directory, const std::vector<int>& heights) {
    const auto master = readSmall(directory + "/master.m3u8");
    if (master.rfind("#EXTM3U", 0) != 0) throw std::runtime_error("invalid HLS master");
    std::vector<std::string> variants;
    bool nextVariant = false;
    for (const auto& line : lines(master)) {
        if (line.rfind("#EXT-X-STREAM-INF:", 0) == 0) {
            if (line.find("BANDWIDTH=") == line.npos || line.find("RESOLUTION=") == line.npos)
                throw std::runtime_error("master missing bitrate/resolution");
            nextVariant = true;
        } else if (line[0] != '#') {
            if (!nextVariant || !safeKey(line)) throw std::runtime_error("invalid variant URI");
            variants.push_back(line); nextVariant = false;
        }
    }
    if (nextVariant || variants.size() != heights.size()) throw std::runtime_error("variant count mismatch");
    std::vector<double> reference;
    for (std::size_t i = 0; i < heights.size(); ++i) {
        const auto expected = std::to_string(heights[i]) + "p/index.m3u8";
        if (std::count(variants.begin(), variants.end(), expected) != 1) throw std::runtime_error("missing rendition");
        const auto text = readSmall(directory + '/' + expected);
        if (text.rfind("#EXTM3U", 0) != 0 || text.find("#EXT-X-ENDLIST") == text.npos)
            throw std::runtime_error("incomplete VOD playlist");
        std::vector<double> durations;
        bool segmentExpected = false;
        bool initSegmentFound = false;
        for (const auto& line : lines(text)) {
            if (line.rfind("#EXT-X-MAP:", 0) == 0) {
                const auto uriMarker = line.find("URI=\"");
                if (initSegmentFound || segmentExpected || !durations.empty() || uriMarker == line.npos)
                    throw std::runtime_error("invalid HLS initialization segment");
                const auto uriStart = uriMarker + 5;
                const auto uriEnd = line.find('\"', uriStart);
                if (uriEnd == line.npos) throw std::runtime_error("invalid HLS initialization segment URI");
                const auto uri = line.substr(uriStart, uriEnd - uriStart);
                if (!safeKey(uri) || uri.find('/') != uri.npos)
                    throw std::runtime_error("unsafe HLS initialization segment URI");
                const auto path = directory + '/' + expected.substr(0, expected.find('/')) + '/' + uri;
                if (!fs::is_regular_file(path) || fs::file_size(path) == 0)
                    throw std::runtime_error("empty/missing HLS initialization segment");
                initSegmentFound = true;
            } else if (line.rfind("#EXTINF:", 0) == 0) {
                if (segmentExpected) throw std::runtime_error("missing segment URI");
                const auto comma = line.find(',');
                const auto value = line.substr(8, comma == line.npos ? line.npos : comma - 8);
                std::size_t used = 0;
                const double duration = std::stod(value, &used);
                if (used != value.size() || !std::isfinite(duration) || duration <= 0 || duration > 4.2)
                    throw std::runtime_error("invalid segment duration");
                durations.push_back(duration); segmentExpected = true;
            } else if (line[0] != '#') {
                if (!segmentExpected || !safeKey(line) || line.find('/') != line.npos ||
                        line.size() < 4 || line.compare(line.size() - 4, 4, ".m4s") != 0)
                    throw std::runtime_error("invalid segment URI");
                const auto path = directory + '/' + std::to_string(heights[i]) + "p/" + line;
                if (!fs::is_regular_file(path) || fs::file_size(path) == 0) throw std::runtime_error("empty/missing segment");
                segmentExpected = false;
            }
        }
        if (!initSegmentFound || segmentExpected || durations.empty())
            throw std::runtime_error("incomplete fMP4 playlist");
        if (i == 0) reference = durations;
        else {
            if (reference.size() != durations.size()) throw std::runtime_error("unaligned segment count");
            for (std::size_t j = 0; j < durations.size(); ++j)
                if (std::abs(reference[j] - durations[j]) > 0.08) throw std::runtime_error("unaligned segment duration");
        }
    }
}
void durableTree(const std::string& root) {
    // File data first, then child directories, finally the root entry.
    std::vector<std::string> directories{root};
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_directory()) { directories.push_back(entry.path().string()); continue; }
        Fd fd(::open(entry.path().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (!fd || ::fsync(fd.get())) throw MediaError("HLS fsync failed",true);
    }
    std::reverse(directories.begin(), directories.end());
    for (const auto& path : directories) {
        Fd fd(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (!fd || ::fsync(fd.get())) throw MediaError("HLS directory fsync failed",true);
    }
}
void validatePoster(const std::string& path) {
    std::error_code error;
    if (!fs::is_regular_file(path, error) || error || fs::file_size(path, error) == 0 || error)
        throw std::runtime_error("thumbnail is missing or empty");
}
}
void MediaWorker::process(const Job& job, const volatile std::sig_atomic_t& stop) {
    if (!safeKey(job.original) || job.original.rfind("originals/", 0) != 0) throw std::runtime_error("invalid source key");
    const auto video = std::to_string(job.video), version = "v" + std::to_string(job.attempt);
    const auto stage = config_.dataRoot + "/staging/" + video + '-' + version;
    const auto publishedParent = config_.dataRoot + "/published/" + video;
    const auto destination = publishedParent + '/' + version;
    const auto log = config_.dataRoot + "/logs/" + video + '-' + version;
    const auto source = config_.dataRoot + '/' + job.original;
    // Attempt increments on every claim, so a crashed attempt is never overwritten.
    if (fs::exists(stage) || fs::exists(destination)) throw std::runtime_error("attempt directory already exists");
    ensureDir(stage); ensureDir(publishedParent);
    runProcess({config_.ffprobe,"-v","error","-protocol_whitelist","file,pipe",
        "-format_whitelist","mov,matroska,webm,avi,mpegts,flv,ogg",
        "-show_streams","-show_format","-of","json",source}, log + "-probe.json", 30, stop);
    const auto probe = nlohmann::json::parse(readSmall(log + "-probe.json"));
    int width = 0, height = 0, videoIndex = -1, audioIndex = -1;
    double rotation = 0;
    for (const auto& stream : probe.at("streams")) {
        const auto type = stream.value("codec_type", "");
        if (type == "video" && videoIndex < 0 && stream.value("disposition", nlohmann::json::object()).value("attached_pic", 0) == 0) {
            width = stream.at("width"); height = stream.at("height"); videoIndex = stream.at("index");
            if (stream.contains("side_data_list")) for (const auto& side : stream.at("side_data_list"))
                if (side.contains("rotation")) rotation = side.at("rotation").get<double>();
            // This first version accepts square-pixel sources to avoid silent aspect-ratio distortion.
            const auto sar = stream.value("sample_aspect_ratio", "1:1");
            if (sar != "1:1" && sar != "0:1" && sar != "N/A") throw std::runtime_error("non-square sample aspect ratio unsupported");
        }
        if (type == "audio" && audioIndex < 0) audioIndex = stream.at("index");
    }
    if (!std::isfinite(rotation) || std::abs(rotation) > 3600) throw std::runtime_error("invalid rotation");
    const auto quarter = static_cast<int>(std::round(rotation / 90.0));
    if (std::abs(rotation - quarter * 90.0) > 0.1) throw std::runtime_error("non-right-angle rotation unsupported");
    if (std::abs(quarter) % 2) std::swap(width, height);
    const double duration = std::stod(probe.at("format").at("duration").get<std::string>());
    if (videoIndex < 0 || width < 2 || height < 2 || width > 8192 || height > 8192 ||
        !std::isfinite(duration) || duration <= 0 || duration > 7200) throw std::runtime_error("source dimensions/duration unsupported");
    const auto plan = makeHlsPlan(config_.ffmpeg, source, stage, videoIndex, audioIndex, height);
    for (int h : plan.heights) ensureDir(stage + '/' + std::to_string(h) + 'p');
    runProcess(plan.arguments, log + "-ffmpeg.log", 7200, stop);
    // Store one deterministic representative frame with the immutable HLS version.
    const double coverSeconds = duration <= 1.0 ? 0.0 : std::min(5.0, std::max(0.0,
        std::min(duration * 0.10, std::max(0.0, duration - 0.05))));
    const auto poster = stage + "/poster.jpg";
    runProcess({config_.ffmpeg,"-nostdin","-hide_banner","-loglevel","error","-y",
        "-i",source,"-ss",std::to_string(coverSeconds),"-frames:v","1",
        "-vf","scale=640:-2","-q:v","3",poster},
        log + "-poster.log", 120, stop);
    validatePoster(poster);
    validate(stage, plan.heights);
    durableTree(stage);
    fs::rename(stage, destination);
    durableTree(publishedParent);
    // Keep the published version immutable even if this database update fails.
    repository_.ready(job, video + '/' + version + "/master.m3u8", duration, width, height);
}
void MediaWorker::run(const volatile std::sig_atomic_t& stop) {
    Fd lock(::open((config_.dataRoot + "/worker.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0640));
    if (!lock || ::flock(lock.get(), LOCK_EX | LOCK_NB)) throw std::runtime_error("another Worker holds data_root/worker.lock");
    repository_.recover(config_.retryAttempts); // Only safe after exclusive single-Worker lock.
    while (!stop) {
        std::optional<Job> job;
        try { job = repository_.claim(); }
        catch (const std::exception& e) { std::cerr << "claim: " << e.what() << '\n'; }
        if (!job) { std::this_thread::sleep_for(std::chrono::seconds(1)); continue; }
        try { process(*job, stop); }
        catch (const std::exception& e) {
            std::cerr << "video " << job->video << ": " << e.what() << '\n';
            if (stop) break; // Leave RUNNING; restart recovers it.
            const auto* mediaError = dynamic_cast<const MediaError*>(&e);
            const bool retryable = (mediaError && mediaError->retryable) ||
                dynamic_cast<const DatabaseError*>(&e) || dynamic_cast<const fs::filesystem_error*>(&e);
            try { repository_.failed(*job,e.what(),retryable,config_.retryAttempts,config_.retryBaseSeconds); }
            catch (const std::exception& dbError) {
                // Stop on uncertain DB state. Restart performs durable recovery.
                throw std::runtime_error(std::string("cannot record failure: ") + dbError.what());
            }
        }
    }
}
}
