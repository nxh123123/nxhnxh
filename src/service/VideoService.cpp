#include "service/VideoService.h"
#include "base/Util.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <map>
#include <array>
#include <cmath>
#include <tuple>
#include <sys/stat.h>
#include <iostream>

namespace sv {
namespace {
std::pair<std::uint64_t,std::string> target(const Request& r) {
    const std::string prefix = "/api/videos/";
    if (r.path.rfind(prefix, 0) != 0) throw HttpError(404, "route not found");
    const auto rest = r.path.substr(prefix.size());
    const auto slash = rest.find('/');
    const auto number = rest.substr(0, slash);
    std::uint64_t id = 0;
    if (!decimal(number, id) || id == 0 || std::to_string(id) != number) throw HttpError(400, "invalid video id");
    return {id, slash == rest.npos ? "" : rest.substr(slash)};
}
std::tuple<std::uint64_t,std::string,std::uint64_t> partTarget(const Request& r) {
    const std::string prefix = "/api/videos/";
    if (r.path.rfind(prefix, 0) != 0) throw HttpError(404, "route not found");
    const auto rest = r.path.substr(prefix.size());
    const auto first = rest.find('/');
    const auto number = rest.substr(0, first);
    std::uint64_t id = 0;
    if (!decimal(number, id) || id == 0 || std::to_string(id) != number || first == rest.npos)
        throw HttpError(400, "invalid video id");
    const auto marker = std::string("/parts/");
    if (rest.compare(first, marker.size(), marker) != 0) throw HttpError(404, "route not found");
    const auto partText = rest.substr(first + marker.size());
    std::uint64_t part = 0;
    if (!decimal(partText, part) || part == 0 || std::to_string(part) != partText)
        throw HttpError(400, "invalid part number");
    return {id, "parts", part};
}
Response jsonResponse(int status, const nlohmann::json& data) {
    Response r; r.status = status; r.body = data.dump(); return r;
}
bool validHash(const std::string& hash) {
    return hash.size() == 64 && hash.find_first_not_of("0123456789abcdef") == hash.npos;
}
std::string queryValue(const std::string& path, const std::string& name) {
    const auto question = path.find('?');
    if (question == path.npos) return {};
    const auto query = path.substr(question + 1);
    const auto prefix = name + '=';
    std::size_t start = 0;
    while (start <= query.size()) {
        const auto amp = query.find('&', start);
        const auto item = query.substr(start, amp == query.npos ? query.npos : amp - start);
        if (item.rfind(prefix, 0) == 0) return item.substr(prefix.size());
        if (amp == query.npos) break;
        start = amp + 1;
    }
    return {};
}
std::vector<std::string> feedTags(const std::string& title) {
    const auto text = lower(title);
    const auto word = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    };
    std::vector<std::string> tags;
    for (const std::string tag : {"Qt", "C++", "Python", "MySQL", "Redis", "Linux", "FFmpeg", "SDL",
                                  "Minecraft", "原神", "王者荣耀", "摄影", "美食", "旅行", "音乐", "电影"}) {
        const auto keyword = lower(tag);
        for (auto start = text.find(keyword); start != text.npos; start = text.find(keyword, start + 1)) {
            const auto end = start + keyword.size();
            if (word(keyword.front()) && ((start > 0 && word(text[start - 1])) ||
                                           (end < text.size() && word(text[end]))))
                continue;
            tags.push_back(tag);
            break;
        }
    }
    return tags;
}
}
bool VideoService::isUpload(const Request& r) {
    return r.method == "PUT" && r.path.rfind("/api/videos/", 0) == 0 &&
           r.path.size() >= 7 && r.path.compare(r.path.size() - 7, 7, "/upload") == 0;
}
bool VideoService::isChunkUpload(const Request& r) {
    if (r.method != "PUT" || r.path.rfind("/api/videos/", 0) != 0) return false;
    const auto marker = r.path.find("/parts/");
    if (marker == r.path.npos) return false;
    std::uint64_t id = 0, part = 0;
    return decimal(r.path.substr(12, marker - 12), id) && id != 0 &&
           decimal(r.path.substr(marker + 7), part) && part != 0;
}
std::shared_ptr<Upload> VideoService::beginUpload(const Request& r) {
    const auto t = target(r);
    if (t.second != "/upload") throw HttpError(404, "route not found");
    if (!r.headers.count("content-length")) throw HttpError(411, "Content-Length required");
    if (r.length == 0 || r.length > config_.maxUploadBytes) throw HttpError(413, "invalid upload size");
    const auto identity = auth_.authenticate(r.header("authorization"));
    const auto row = repository_.ownedVideo(identity.user, t.first);
    if (row.at("state") != "UPLOADING") throw HttpError(409, "video no longer accepts upload");
    if (row.at("upload_mode") != "whole") throw HttpError(409, "use the parts endpoint for this upload");
    if (std::stoull(row.at("upload_bytes")) != r.length) throw HttpError(400, "size differs from create request");
    // begin takes an exclusive lock and refuses an already published original.
    auto upload = store_.begin(t.first, r.length);
    if (repository_.ownedVideo(identity.user,t.first).at("state") != "UPLOADING")
        throw HttpError(409, "upload cancelled while waiting for lock");
    return upload;
}
std::shared_ptr<Upload> VideoService::beginChunkUpload(const Request& r) {
    if (!r.headers.count("content-length")) throw HttpError(411, "Content-Length required");
    const auto parsed = partTarget(r);
    const auto id = std::get<0>(parsed), part = std::get<2>(parsed);
    const auto identity = auth_.authenticate(r.header("authorization"));
    const auto row = repository_.ownedVideo(identity.user, id);
    if (row.at("state") != "UPLOADING") throw HttpError(409, "video no longer accepts parts");
    if (row.at("upload_mode") != "chunks") throw HttpError(409, "use whole upload for this task");
    const auto hash = lower(r.header("x-part-sha256"));
    if (!validHash(hash)) throw HttpError(400, "X-Part-SHA256 required");
    const auto total = std::stoull(row.at("upload_bytes"));
    const auto chunk = std::stoull(row.at("chunk_size"));
    const auto count = (total + chunk - 1) / chunk;
    if (part == 0 || part > count) throw HttpError(400, "part number out of range");
    const auto expected = std::min(chunk, total - (part - 1) * chunk);
    if (r.length != expected) throw HttpError(400, "part size differs from upload layout");
    auto upload = store_.beginPart(id, part, expected);
    if (repository_.ownedVideo(identity.user,id).at("state") != "UPLOADING")
        throw HttpError(409, "upload no longer active");
    upload->expectedSha256 = hash;
    return upload;
}
std::optional<Response> VideoService::writeUpload(const std::shared_ptr<Upload>& u, const std::string& bytes) {
    store_.write(*u, bytes);
    if (u->written != u->expected) return {};
    if (u->chunk) {
        const auto sha = store_.publishPart(*u);
        repository_.recordPart(u->id, u->partNumber, u->expected, sha);
        std::cerr << "upload part video=" << u->id << " part=" << u->partNumber << " bytes=" << u->expected << '\n';
        return jsonResponse(201, {{"video_id",u->id},{"part_number",u->partNumber},{"bytes",u->expected},{"sha256",sha}});
    }
    store_.publish(*u);
    repository_.finishUpload(u->id, u->key, store_.sha256Key(u->key));
    u->lock.reset();
    return jsonResponse(202, {{"id",u->id},{"state","QUEUED"}});
}
Rows VideoService::interestCandidates(std::uint64_t user, std::size_t limit) {
    constexpr std::uint64_t historyLimit = 50;
    constexpr int tagWeight = 2;
    std::map<std::string, int> categoryScores, tagScores;
    for (const auto& row : repository_.feedInteractions(user, historyLimit)) {
        const auto weight = std::stoi(row.at("weight"));
        categoryScores[store_.category(std::stoull(row.at("id")))] += weight;
        for (const auto& tag : feedTags(row.at("original_name"))) tagScores[tag] += weight;
    }
    if (categoryScores.empty()) return {};

    const auto scoreFor = [](const auto& scores, const std::string& key) {
        const auto it = scores.find(key);
        return it == scores.end() ? 0 : it->second;
    };
    // Keep the database's heat/time order for candidates with the same interest score.
    std::multimap<int, Row, std::greater<int>> ranked;
    for (auto& row : repository_.feedInterestCandidates(user)) {
        const auto category = store_.category(std::stoull(row.at("id")));
        auto score = scoreFor(categoryScores, category);
        for (const auto& tag : feedTags(row.at("original_name"))) score += tagWeight * scoreFor(tagScores, tag);
        if (score > 0) ranked.emplace(score, std::move(row));
    }
    Rows candidates;
    for (auto& entry : ranked) {
        if (candidates.size() == limit) break;
        entry.second["interest_score"] = std::to_string(entry.first);
        candidates.push_back(std::move(entry.second));
    }
    return candidates;
}

Response VideoService::feed(std::uint64_t user, const std::string& scheme) {
    constexpr std::size_t pageSize = 30;
    const auto candidates = repository_.feedCandidates(2 * pageSize);
    Rows interested;
    try {
        interested = interestCandidates(user, 2 * pageSize);
    } catch (const DatabaseError& error) {
        std::cerr << "feed interest lookup failed: " << error.what() << '\n';
    }
    const auto loadCollaborative = [&](auto lookup, const char* source) -> Rows {
        try {
            return (repository_.*lookup)(user, 2 * pageSize);
        } catch (const DatabaseError& error) {
            std::cerr << "feed " << source << " lookup failed: " << error.what() << '\n';
            return {};
        }
    };
    const Rows similarItems = scheme == "b" ? Rows{} : loadCollaborative(&Repository::feedItemCandidates, "itemcf");
    const Rows similarUsers = scheme == "d" ? loadCollaborative(&Repository::feedUserCandidates, "usercf") : Rows{};
    constexpr double halfLifeSeconds = 7 * 24 * 60 * 60;
    constexpr std::array<const char*, 5> signals{"interest", "hot", "fresh", "itemcf", "usercf"};
    constexpr std::array<double, 5> weights{0.35, 0.20, 0.15, 0.18, 0.12};
    struct Candidate {
        const Row* row = nullptr;
        std::array<double, 5> scores{};
        std::array<double, 2> rawCf{};
        std::size_t primary = 2;
        double total = 0;
    };
    std::map<std::uint64_t, Candidate> merged;
    const auto merge = [&](const Rows& rows, std::size_t signal, const char* scoreField) {
        for (const auto& row : rows) {
            auto& candidate = merged[std::stoull(row.at("id"))];
            if (!candidate.row) candidate.row = &row;
            if (scoreField) candidate.scores[signal] = std::stod(row.at(scoreField));
        }
    };
    merge(candidates, 2, nullptr);
    merge(interested, 0, "interest_score");
    merge(similarItems, 3, "cf_score");
    merge(similarUsers, 4, "cf_score");

    std::vector<Candidate*> ranked;
    // Floors keep a single weak signal from immediately receiving a perfect score.
    std::array<double, 5> scales{4.0, std::log1p(5.0), 1.0, 1.0, 1.0};
    for (auto& entry : merged) {
        auto& candidate = entry.second;
        const auto& row = *candidate.row;
        const auto& manifest = row.at("manifest_key");
        if (!safeKey(manifest)) continue;
        try {
            if (store_.openPublished(manifest)->size == 0) continue;
        } catch (const HttpError& error) {
            if (error.status != 404) throw;
            continue;
        }
        candidate.scores[1] = std::log1p(std::stod(row.at("heat")));
        candidate.scores[2] = std::exp2(-std::stod(row.at("age_seconds")) / halfLifeSeconds);
        candidate.rawCf = {candidate.scores[3], candidate.scores[4]};
        for (std::size_t i = 0; i < scales.size(); ++i)
            scales[i] = std::max(scales[i], candidate.scores[i]);
        ranked.push_back(&candidate);
    }
    for (auto* candidate : ranked) {
        double largestContribution = -1;
        for (std::size_t i = 0; i < weights.size(); ++i) {
            candidate->scores[i] /= scales[i];
            const double contribution = weights[i] * candidate->scores[i];
            candidate->total += contribution;
            if (contribution > largestContribution) {
                largestContribution = contribution;
                candidate->primary = i;
            }
        }
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const Candidate* a, const Candidate* b) {
        if (a->total != b->total) return a->total > b->total;
        const auto& timeA = a->row->at("created_at");
        const auto& timeB = b->row->at("created_at");
        if (timeA != timeB) return timeA > timeB;
        return std::stoull(a->row->at("id")) > std::stoull(b->row->at("id"));
    });

    auto videos = nlohmann::json::array();
    for (const auto* candidate : ranked) {
        if (videos.size() == pageSize) break;
        const auto* row = candidate->row;
        const auto& id = row->at("id");
        auto scores = nlohmann::json::object();
        for (std::size_t i = 0; i < signals.size(); ++i)
            scores[signals[i]] = candidate->scores[i];
        nlohmann::json video = {{"id",id},{"original_name",row->at("original_name")},
            {"state",row->at("state")},{"duration",std::stod(row->at("duration"))},
            {"category",store_.category(std::stoull(id))},{"created_at",row->at("created_at")},
            {"tags",feedTags(row->at("original_name"))},{"recommendation_source",signals[candidate->primary]},
            {"rank_score",candidate->total},{"normalized_scores",scores},
            {"thumbnail_url",config_.publicBaseUrl + "/api/videos/" + id + "/thumbnail"}};
        if (candidate->scores[0] > 0)
            video["interest_score"] = static_cast<int>(std::lround(candidate->scores[0] * scales[0]));
        if (candidate->primary == 3 || candidate->primary == 4)
            video["cf_score"] = candidate->rawCf[candidate->primary - 3];
        videos.push_back(std::move(video));
    }
    return jsonResponse(200, {{"videos",videos},{"scheme",scheme}});
}

namespace {
Response tokenResponse(const AuthTokens& tokens) {
    auto response = jsonResponse(200, {
        {"token",tokens.accessToken}, {"expires_in",tokens.accessSeconds},
        {"access_token",tokens.accessToken}, {"access_expires_in",tokens.accessSeconds},
        {"refresh_token",tokens.refreshToken}, {"refresh_expires_in",tokens.refreshSeconds},
    });
    response.headers["Cache-Control"] = "no-store";
    return response;
}
nlohmann::json authBody(const Request& request) {
    auto data = nlohmann::json::parse(request.body, nullptr, false);
    if (!data.is_object()) throw HttpError(400, "valid JSON body required");
    return data;
}
}
Response VideoService::handle(const Request& r) {
    if ((r.path == "/api/auth/register" || r.path == "/api/auth/login") && r.method == "POST") {
        const auto data = authBody(r);
        if (!data.contains("username") || !data["username"].is_string() ||
            !data.contains("password") || !data["password"].is_string()) throw HttpError(400, "username/password strings required");
        const auto name = data["username"].get<std::string>(), password = data["password"].get<std::string>();
        if (r.path == "/api/auth/register") return jsonResponse(201, {{"id",auth_.registerUser(name,password)}});
        return tokenResponse(auth_.login(name,password));
    }
    const bool refresh = r.path == "/api/auth/refresh";
    const bool logoutWithRefresh = r.path == "/api/auth/logout" && r.length != 0;
    if (r.method == "POST" && (refresh || logoutWithRefresh)) {
        const auto data = authBody(r);
        if (!data.contains("refresh_token") || !data["refresh_token"].is_string())
            throw HttpError(400, "refresh_token string required");
        const auto token = data["refresh_token"].get<std::string>();
        if (refresh) return tokenResponse(auth_.refresh(token));
        auth_.logoutRefresh(token);
        return jsonResponse(200, {{"ok",true}});
    }
    if (r.length != 0) throw HttpError(400, "this endpoint accepts no body");
    if (r.path == "/healthz" && r.method == "GET") return jsonResponse(200, {{"ok",true}});
    if (r.path.rfind("/media/",0) == 0 && (r.method == "GET" || r.method == "HEAD")) {
        // Ticket stays in the directory prefix, so relative HLS child URIs retain it.
        const auto rest = r.path.substr(7);
        const auto slash = rest.find('/');
        if (slash == rest.npos) throw HttpError(400, "media ticket/path required");
        const auto key = rest.substr(slash+1);
        const auto idEnd = key.find('/');
        std::uint64_t video = 0;
        if (!safeKey(key) || idEnd == key.npos || !decimal(key.substr(0,idEnd),video) || video == 0)
            throw HttpError(400, "invalid media path");
        auth_.checkGrant(rest.substr(0,slash),video);
        const auto row = repository_.findVideo(video);
        if (row.at("state") != "READY" || row.at("visibility") != "PUBLIC")
            throw HttpError(404, "video not available");
        const auto manifest = row.at("manifest_key");
        const auto versionPrefix = manifest.substr(0,manifest.rfind('/')+1);
        if (key.rfind(versionPrefix,0) != 0) throw HttpError(404, "version not available");
        return media(r,key);
    }
    const auto identity = auth_.authenticate(r.header("authorization"));
    if (r.method == "GET" && (r.path == "/api/feed" || r.path.rfind("/api/feed?", 0) == 0)) {
        auto scheme = queryValue(r.path, "scheme");
        if (scheme.empty()) scheme = "d";
        if (scheme != "b" && scheme != "c" && scheme != "d")
            throw HttpError(400, "scheme must be b, c, or d");
        return feed(identity.user, scheme);
    }
    if (r.path == "/api/auth/logout" && r.method == "POST") {
        auth_.logout(identity); return jsonResponse(200, {{"ok",true}});
    }
    if (r.path == "/api/me" && r.method == "GET") {
        auto result = nlohmann::json(auth_.me(identity)); result["max_upload_bytes"] = config_.maxUploadBytes;
        return jsonResponse(200,result);
    }
    if (r.method == "GET" && r.path == "/api/me/videos") {
        nlohmann::json videos = nlohmann::json::array();
        for (const auto& row : repository_.listVideos(identity.user)) {
            const auto rowCategory = store_.category(std::stoull(row.at("id")));
            auto item = nlohmann::json(row);
            item["category"] = rowCategory;
            if (row.at("state") == "READY")
                item["thumbnail_url"] = config_.publicBaseUrl + "/api/videos/" + row.at("id") + "/thumbnail";
            videos.push_back(std::move(item));
        }
        return jsonResponse(200, {{"videos", videos}});
    }
    if (r.method == "GET" && (r.path == "/api/videos" || r.path.rfind("/api/videos?", 0) == 0)) {
        const auto category = queryValue(r.path, "category");
        if (!category.empty() && category != "life" && category != "knowledge" &&
                category != "entertainment" && category != "game")
            throw HttpError(400, "invalid category");
        nlohmann::json videos = nlohmann::json::array();
        for (const auto& row : repository_.listPublicVideos()) {
            const auto rowCategory = store_.category(std::stoull(row.at("id")));
            if (!category.empty() && rowCategory != category) continue;
            auto item = nlohmann::json(row);
            item["category"] = rowCategory;
            if (row.at("state") == "READY")
                item["thumbnail_url"] = config_.publicBaseUrl + "/api/videos/" + row.at("id") + "/thumbnail";
            videos.push_back(std::move(item));
        }
        return jsonResponse(200, {{"videos", videos}});
    }
    if (r.method == "GET" && (r.path == "/api/me/favorites" || r.path.rfind("/api/me/favorites?", 0) == 0)) {
        std::uint64_t limit = 20;
        const auto limitText = queryValue(r.path, "limit");
        if (!limitText.empty() && (!decimal(limitText, limit) || limit == 0 || limit > 100))
            throw HttpError(400, "limit must be between 1 and 100");
        nlohmann::json items = nlohmann::json::array();
        for (const auto& row : repository_.favoriteVideos(identity.user, limit)) {
            const auto id = std::stoull(row.at("id"));
            auto item = nlohmann::json({{"video_id",id},{"title",row.at("original_name")},
                {"category",store_.category(id)},{"state",row.at("state")},
                {"duration",std::stod(row.at("duration"))},{"favorited_at",row.at("favorited_at")},
                {"favorited",true},{"thumbnail_url",config_.publicBaseUrl + "/api/videos/" + std::to_string(id) + "/thumbnail"}});
            const auto stats = repository_.interaction(identity.user, id);
            item["liked"] = stats.at("liked") == "1";
            item["like_count"] = std::stoull(stats.at("like_count"));
            item["favorite_count"] = std::stoull(stats.at("favorite_count"));
            items.push_back(std::move(item));
        }
        return jsonResponse(200, {{"items",items},{"next_cursor",nullptr}});
    }
    if (r.path == "/api/videos" && r.method == "POST") {
        const auto fileName = r.header("x-file-name");
        const auto requestedTitle = r.header("x-video-title");
        const auto name = requestedTitle.empty() ? fileName : requestedTitle;
        const auto category = r.header("x-category");
        std::uint64_t bytes = 0;
        if (fileName.empty() || fileName.size() > 255 || name.empty() || name.size() > 255)
            throw HttpError(400, "video name requires 1..255 bytes");
        for (unsigned char c : name) if (c < 32 || c == 127) throw HttpError(400, "video name contains control characters");
        if (category != "life" && category != "knowledge" && category != "entertainment" && category != "game")
            throw HttpError(400, "invalid category");
        if (!decimal(r.header("x-file-size"), bytes) || bytes == 0 || bytes > config_.maxUploadBytes)
            throw HttpError(413, "invalid X-File-Size");
        const auto hash = lower(r.header("x-file-sha256"));
        if (!hash.empty() && !validHash(hash)) throw HttpError(400, "invalid X-File-SHA256");
        const auto requestKey = r.header("x-upload-key");
        if (requestKey.size() > 64 || (!requestKey.empty() && requestKey.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != requestKey.npos))
            throw HttpError(400, "invalid X-Upload-Key");
        const auto id = repository_.createVideo(identity.user, name, bytes, hash, config_.uploadChunkBytes, requestKey);
        auto lock = store_.lockUpload(id);
        auto current = repository_.ownedVideo(identity.user,id);
        bool instant = false;
        if (current.at("state") == "UPLOADING") {
            store_.setCategory(id, category);
            if (!hash.empty()) {
                const auto key = "originals/" + std::to_string(id) + "/source.bin";
                struct stat st{};
                const auto path = config_.dataRoot + '/' + key;
                // Also recover a prior POST whose file publication succeeded before its DB commit.
                if (::lstat(path.c_str(), &st) == 0) {
                    store_.existingOriginal(id,bytes);
                    if (store_.sha256Key(key) != hash) throw HttpError(422,"original SHA256 mismatch");
                    repository_.finishUpload(id,key,hash);
                    instant = true;
                } else {
                    if (errno != ENOENT) throw std::runtime_error("original stat failed");
                    const auto candidate = repository_.reusableOriginal(identity.user,hash,bytes,id);
                    if (candidate && store_.sha256Key(candidate->at("original_key")) == hash &&
                            store_.linkExistingOriginal(id,candidate->at("original_key"),bytes)) {
                        repository_.finishUpload(id,key,hash);
                        instant = true;
                    }
                }
            }
            current = repository_.ownedVideo(identity.user,id);
        }
        const auto chunk = std::stoull(current.at("chunk_size"));
        return jsonResponse(201, {{"id",id},{"state",current.at("state")},{"instant",instant},
            {"upload_url",config_.publicBaseUrl + "/api/videos/" + std::to_string(id) + "/upload"},
            {"chunk_size",chunk},{"part_count",(bytes - 1) / chunk + 1},
            {"upload_mode",current.at("upload_mode")}});
    }
    const auto t = target(r);
    const bool publicRoute = t.second == "/thumbnail" || t.second == "/playback" ||
        t.second == "/interaction" || t.second == "/like" || t.second == "/favorite";
    const auto row = publicRoute ? repository_.publicVideo(t.first) : repository_.ownedVideo(identity.user,t.first);
    if (t.second.empty() && r.method == "GET") return jsonResponse(200, row);
    if (t.second == "/publish" && r.method == "POST") {
        repository_.setVisibility(identity.user, t.first, true);
        return jsonResponse(200, repository_.ownedVideo(identity.user,t.first));
    }
    if (t.second == "/unpublish" && r.method == "POST") {
        repository_.setVisibility(identity.user, t.first, false);
        return jsonResponse(200, repository_.ownedVideo(identity.user,t.first));
    }
    if (t.second.empty() && r.method == "DELETE") {
        auto lock = store_.lockUpload(t.first);
        const auto latest = repository_.ownedVideo(identity.user, t.first);
        if (latest.at("state") == "QUEUED" || latest.at("state") == "PROCESSING")
            throw HttpError(409, "video is still processing; retry after it finishes");
        store_.removeVideo(t.first);
        repository_.removeVideo(identity.user, t.first);
        return jsonResponse(200, {{"id",t.first},{"deleted",true}});
    }
    if (t.second == "/thumbnail" && (r.method == "GET" || r.method == "HEAD")) {
        if (row.at("state") != "READY") throw HttpError(409, "thumbnail not ready");
        const auto manifest = row.at("manifest_key");
        const auto slash = manifest.rfind('/');
        if (slash == manifest.npos) throw HttpError(404, "thumbnail not available");
        return media(r, manifest.substr(0, slash + 1) + "poster.jpg");
    }
    if (t.second == "/upload-status" && r.method == "GET") {
        // Exclusive while reconciling durable files with progress rows; never race a writer.
        auto lock = store_.lockUpload(t.first);
        const auto latest = repository_.ownedVideo(identity.user,t.first);
        const auto total = std::stoull(latest.at("upload_bytes"));
        const auto chunk = std::stoull(latest.at("chunk_size"));
        const auto count = (total - 1) / chunk + 1;
        nlohmann::json parts = nlohmann::json::array();
        if (latest.at("state") == "UPLOADING" && latest.at("upload_mode") == "chunks") {
            for (const auto& part : repository_.uploadParts(t.first)) {
                const auto number = std::stoull(part.at("part_number"));
                const auto size = std::stoull(part.at("bytes"));
                if (number == 0 || number > count || size != std::min(chunk,total-(number-1)*chunk) ||
                        !store_.validPart(t.first,number,size,part.at("sha256"))) {
                    store_.removePart(t.first,number);
                    repository_.forgetPart(t.first,number);
                    continue;
                }
                parts.push_back({{"part_number",number},{"bytes",size},{"sha256",part.at("sha256")}});
            }
        }
        return jsonResponse(200, {{"video_id",t.first},{"state",latest.at("state")},{"upload_bytes",total},
            {"upload_mode",latest.at("upload_mode")},{"expected_sha256",latest.at("expected_sha256")},
            {"chunk_size",chunk},{"part_count",count},{"parts",parts}});
    }
    if (t.second == "/cancel" && r.method == "POST") {
        auto lock = store_.lockUpload(t.first);
        const auto latest = repository_.ownedVideo(identity.user,t.first);
        if (latest.at("state") != "CANCELLED") {
            if (latest.at("state") != "UPLOADING") throw HttpError(409, "only incomplete uploads can be cancelled");
            store_.discardPartial(t.first);
            store_.removeCategory(t.first);
        }
        repository_.cancel(identity.user,t.first);
        return jsonResponse(200,repository_.ownedVideo(identity.user,t.first));
    }
    if (t.second == "/complete" && r.method == "POST") return complete(identity.user,t.first);
    if (t.second == "/playback" && r.method == "GET") {
        const auto ticket = auth_.grant(identity,t.first);
        return jsonResponse(200, {{"id",t.first},{"title",row.at("original_name")},{"duration",row.at("duration")},
            {"thumbnail_url",config_.publicBaseUrl + "/api/videos/" + std::to_string(t.first) + "/thumbnail"},
            {"protocol","hls"},{"expires_in",config_.playbackSeconds},
            {"url",config_.publicBaseUrl + "/media/" + ticket + '/' + row.at("manifest_key")}});
    }
    if (t.second == "/interaction" && r.method == "GET") {
        const auto stats = repository_.interaction(identity.user, t.first);
        return jsonResponse(200, {{"video_id",t.first},{"liked",stats.at("liked") == "1"},
            {"favorited",stats.at("favorited") == "1"},{"like_count",std::stoull(stats.at("like_count"))},
            {"favorite_count",std::stoull(stats.at("favorite_count"))}});
    }
    if (t.second == "/like" && (r.method == "PUT" || r.method == "DELETE")) {
        if (r.method == "PUT") repository_.addLike(identity.user, t.first);
        else repository_.removeLike(identity.user, t.first);
        const auto stats = repository_.interaction(identity.user, t.first);
        return jsonResponse(200, {{"video_id",t.first},{"liked",stats.at("liked") == "1"},
            {"favorited",stats.at("favorited") == "1"},{"like_count",std::stoull(stats.at("like_count"))},
            {"favorite_count",std::stoull(stats.at("favorite_count"))}});
    }
    if (t.second == "/favorite" && (r.method == "PUT" || r.method == "DELETE")) {
        if (r.method == "PUT") repository_.addFavorite(identity.user, t.first);
        else repository_.removeFavorite(identity.user, t.first);
        const auto stats = repository_.interaction(identity.user, t.first);
        return jsonResponse(200, {{"video_id",t.first},{"liked",stats.at("liked") == "1"},
            {"favorited",stats.at("favorited") == "1"},{"like_count",std::stoull(stats.at("like_count"))},
            {"favorite_count",std::stoull(stats.at("favorite_count"))}});
    }
    throw HttpError(404, "route not found");
}
Response VideoService::complete(std::uint64_t user, std::uint64_t id) {
    auto lock = store_.lockUpload(id);
    const auto row = repository_.ownedVideo(user,id);
    if (row.at("state") == "CANCELLED") throw HttpError(409,"upload cancelled");
    if (row.at("state") != "UPLOADING") {
        store_.cleanupParts(id); // A retry also repairs post-commit cleanup failure.
        return jsonResponse(200,row);
    }
    const auto total = std::stoull(row.at("upload_bytes"));
    const auto chunk = std::stoull(row.at("chunk_size"));
    auto key = "originals/" + std::to_string(id) + "/source.bin";
    struct stat st{};
    if (::lstat((config_.dataRoot + '/' + key).c_str(), &st) == 0) {
        store_.existingOriginal(id,total);
    } else {
        if (errno != ENOENT) throw std::runtime_error("original stat failed");
        if (row.at("upload_mode") != "chunks") throw HttpError(409,"complete original not available");
        const auto count = (total - 1) / chunk + 1;
        const auto parts = repository_.uploadParts(id);
        if (parts.size() != count) throw HttpError(409,"upload parts incomplete");
        std::vector<std::string> hashes;
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto& part = parts.at(i);
            if (std::stoull(part.at("part_number")) != i+1 ||
                    std::stoull(part.at("bytes")) != std::min(chunk,total-i*chunk))
                throw HttpError(409,"upload layout invalid");
            hashes.push_back(part.at("sha256"));
        }
        key = store_.mergeParts(id,total,chunk,hashes,row.at("expected_sha256"));
    }
    const auto hash = store_.sha256Key(key);
    if (!row.at("expected_sha256").empty() && hash != row.at("expected_sha256"))
        throw HttpError(422,"original SHA256 mismatch");
    repository_.finishUpload(id,key,hash);
    // Storage and SQL are not one transaction: keep the original and allow complete to retry.
    try { store_.cleanupParts(id); }
    catch (const std::exception& e) { std::cerr << "upload cleanup video=" << id << ": " << e.what() << '\n'; }
    std::cerr << "upload complete video=" << id << " bytes=" << total << '\n';
    return jsonResponse(202,repository_.ownedVideo(user,id));
}
void VideoService::expireUploads() {
    for (const auto& row : repository_.expiredUploads()) {
        const auto id = std::stoull(row.at("id")), user = std::stoull(row.at("user_id"));
        try {
            auto lock = store_.lockUpload(id);
            const auto latest = repository_.ownedVideo(user,id);
            if (latest.at("state") != "UPLOADING") continue;
            // Recheck age under the storage lock so a just-finished part cannot expire.
            bool stale = false;
            for (const auto& candidate : repository_.expiredUploads()) if (candidate.at("id") == row.at("id")) stale = true;
            if (!stale) continue;
            struct stat st{};
            const auto path = config_.dataRoot + "/originals/" + std::to_string(id) + "/source.bin";
            if (::lstat(path.c_str(),&st) == 0) {
                lock.reset(); complete(user,id); continue;
            }
            if (errno != ENOENT) throw std::runtime_error("original stat failed");
            store_.discardPartial(id);
            store_.removeCategory(id);
            repository_.cancel(user,id);
            std::cerr << "expired upload video=" << id << '\n';
        } catch (const HttpError& e) {
            if (e.status != 409) std::cerr << "expiry video=" << id << ": " << e.what() << '\n';
        } catch (const std::exception& e) { std::cerr << "expiry video=" << id << ": " << e.what() << '\n'; }
    }
}
Response VideoService::media(const Request& r, const std::string& key) {
        auto file = store_.openPublished(key);
        Response response;
        response.file = file;
        response.head = r.method == "HEAD";
        response.headers["Accept-Ranges"] = "bytes";
        response.headers["Cache-Control"] = "private, no-store";
        if (key.size() >= 5 && key.compare(key.size() - 5, 5, ".m3u8") == 0)
            response.type = "application/vnd.apple.mpegurl";
        else if (key.size() >= 4 && key.compare(key.size() - 4, 4, ".jpg") == 0)
            response.type = "image/jpeg";
        else if (key.size() >= 4 && key.compare(key.size() - 4, 4, ".m4s") == 0)
            response.type = "video/iso.segment";
        else if (key.size() >= 4 && key.compare(key.size() - 4, 4, ".mp4") == 0)
            response.type = "video/mp4";
        else response.type = "video/mp2t";
        try {
            const auto range = parseRange(r.header("range"), file->size);
            response.offset = range.offset; response.length = range.length;
            if (r.headers.count("range")) {
                if (r.header("range").empty()) throw HttpError(416, "empty range");
                response.status = 206;
                response.headers["Content-Range"] = "bytes " + std::to_string(range.offset) + '-' +
                    std::to_string(range.offset + range.length - 1) + '/' + std::to_string(file->size);
            }
        } catch (const HttpError& e) {
            auto error = errorResponse(e.status, e.what());
            error.head = response.head;
            error.headers["Content-Range"] = "bytes */" + std::to_string(file->size);
            return error;
        }
        return response;
}
}
