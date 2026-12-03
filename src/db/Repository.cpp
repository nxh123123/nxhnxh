#include "db/Repository.h"
#include "base/Util.h"
#include <algorithm>
#include "base/RetryPolicy.h"

namespace sv {
namespace {
constexpr const char* feedEligibility = "v.state='READY' AND v.visibility='PUBLIC' AND v.manifest_key<>''";
constexpr const char* feedColumns = "v.id, v.original_name, v.state, v.duration, v.created_at, v.manifest_key, "
    "GREATEST(0, TIMESTAMPDIFF(SECOND,v.created_at,NOW())) AS age_seconds";
constexpr const char* feedHeat =
    "(SELECT COUNT(*) FROM video_likes l WHERE l.video_id=v.id) "
    "+ 2 * (SELECT COUNT(*) FROM video_favorites f WHERE f.video_id=v.id)";
constexpr const char* feedUnseen =
    " AND NOT EXISTS (SELECT 1 FROM video_likes l WHERE l.user_id=? AND l.video_id=v.id)"
    " AND NOT EXISTS (SELECT 1 FROM video_favorites f WHERE f.user_id=? AND f.video_id=v.id)";
constexpr const char* userInteractions =
    "  SELECT video_id, created_at, 1 AS weight FROM video_likes WHERE user_id=?"
    "  UNION ALL SELECT video_id, created_at, 2 AS weight FROM video_favorites WHERE user_id=?";

std::string similarityCtes(const std::string& entity, const std::string& signal,
                           const std::string& sourceFilter = {}) {
    return "cf_interactions AS ("
        "  SELECT i." + entity + " AS entity_id, i." + signal + " AS signal_id "
        "  FROM (SELECT user_id,video_id FROM video_likes UNION "
        "        SELECT user_id,video_id FROM video_favorites) i "
        "  JOIN videos v ON v.id=i.video_id WHERE " + feedEligibility +
        "), totals AS ("
        "  SELECT entity_id, COUNT(*) AS degree FROM cf_interactions GROUP BY entity_id"
        "), overlaps AS ("
        "  SELECT a.entity_id AS source_id, b.entity_id AS neighbor_id, COUNT(*) AS common_count "
        "  FROM cf_interactions a JOIN cf_interactions b ON a.signal_id=b.signal_id AND a.entity_id<>b.entity_id "
        + sourceFilter + " GROUP BY a.entity_id,b.entity_id HAVING COUNT(*)>=2"
        "), similarities AS ("
        "  SELECT o.*, o.common_count/SQRT(1.0*a.degree*b.degree) AS similarity "
        "  FROM overlaps o JOIN totals a ON a.entity_id=o.source_id JOIN totals b ON b.entity_id=o.neighbor_id"
        "), ranked AS ("
        "  SELECT s.*, ROW_NUMBER() OVER (PARTITION BY source_id "
        "      ORDER BY similarity DESC, common_count DESC, neighbor_id ASC) AS position_in_list "
        "  FROM similarities s"
        "), neighbors AS (SELECT source_id,neighbor_id,similarity,common_count FROM ranked WHERE position_in_list<=20)";
}

void rebuildSimilarity(MYSQL* db, const std::string& table, const std::string& source,
                       const std::string& neighbor, const std::string& entity, const std::string& signal) {
    query(db, "DELETE FROM " + table);
    query(db, "INSERT INTO " + table + "(" + source + "," + neighbor + ",similarity,common_count) WITH " +
        similarityCtes(entity, signal) + " SELECT source_id,neighbor_id,similarity,common_count FROM neighbors");
}

bool hasSimilarityTable(MYSQL* db, const char* table) {
    return !query(db, "SELECT 1 FROM information_schema.tables WHERE table_schema=DATABASE() AND table_name=?",
                  {table}).empty();
}
}

std::uint64_t Repository::createVideo(std::uint64_t user, const std::string& name, std::uint64_t bytes,
                                      const std::string& hash, std::uint64_t chunkBytes, const std::string& requestKey) {
    auto c = db_.acquire();
    Transaction tx(c.db);
    const auto uid = std::to_string(user);
    const auto account = query(c.db, "SELECT quota_bytes,reserved_bytes FROM users WHERE id=? FOR UPDATE", {uid}).at(0);
    if (!requestKey.empty()) {
        auto prior = query(c.db, "SELECT id,upload_bytes,expected_sha256 FROM videos WHERE user_id=? AND create_key=?", {uid,requestKey});
        if (!prior.empty()) {
            if (prior[0].at("upload_bytes") != std::to_string(bytes) || prior[0].at("expected_sha256") != hash)
                throw HttpError(409, "creation key already used for another file");
            tx.commit(); return std::stoull(prior[0].at("id"));
        }
    }
    const auto quota = std::stoull(account.at("quota_bytes")), reserved = std::stoull(account.at("reserved_bytes"));
    if (reserved > quota || bytes > quota - reserved) throw HttpError(409, "user quota exceeded");
    query(c.db, "INSERT INTO videos(user_id,original_name,upload_bytes,chunk_size,expected_sha256,upload_mode,create_key,state) "
               "VALUES(?,?,?,?,?,?,NULLIF(?,''),'UPLOADING')",
          {uid,name,std::to_string(bytes),std::to_string(chunkBytes),hash,hash.empty()?"whole":"chunks",requestKey});
    const auto id = std::stoull(query(c.db, "SELECT LAST_INSERT_ID() AS id").at(0).at("id"));
    query(c.db, "UPDATE users SET reserved_bytes=reserved_bytes+? WHERE id=?", {std::to_string(bytes),uid});
    tx.commit(); return id;
}
Row Repository::findVideo(std::uint64_t id) {
    auto c = db_.acquire();
    auto rows = query(c.db, "SELECT * FROM videos WHERE id=?", {std::to_string(id)});
    if (rows.empty()) throw HttpError(404, "video not found");
    return rows.front();
}
void Repository::finishUpload(std::uint64_t id, const std::string& key, const std::string& sha256) {
    auto c = db_.acquire();
    Transaction tx(c.db);
    const auto s = std::to_string(id);
    auto rows = query(c.db, "SELECT state,upload_bytes FROM videos WHERE id=? FOR UPDATE", {s});
    if (rows.empty()) throw HttpError(404, "video not found");
    if (rows[0].at("state") == "UPLOADING") {
        query(c.db, "UPDATE videos SET original_key=?,content_sha256=?,state='QUEUED' WHERE id=?", {key,sha256,s});
        // reserved_bytes already accounts for both retained originals and active uploads.
        query(c.db, "DELETE FROM upload_parts WHERE video_id=?", {s});
        query(c.db, "INSERT INTO jobs(video_id,state) VALUES(?,'QUEUED')", {s});
    } // Already queued/processing/ready/failed means this operation has committed before.
    else if (rows[0].at("state") == "CANCELLED") throw HttpError(409, "upload cancelled");
    tx.commit();
}
void Repository::recordPart(std::uint64_t id, std::uint64_t part, std::uint64_t bytes, const std::string& sha256) {
    auto c = db_.acquire(); Transaction tx(c.db);
    auto state = query(c.db, "SELECT state FROM videos WHERE id=? FOR UPDATE", {std::to_string(id)});
    if (state.empty() || state[0].at("state") != "UPLOADING") throw HttpError(409, "upload no longer active");
    auto prior = query(c.db, "SELECT sha256 FROM upload_parts WHERE video_id=? AND part_number=?", {std::to_string(id),std::to_string(part)});
    if (!prior.empty() && prior[0].at("sha256") != sha256) throw HttpError(409, "part content changed");
    query(c.db, "INSERT INTO upload_parts(video_id,part_number,bytes,sha256) VALUES(?,?,?,?) "
               "ON DUPLICATE KEY UPDATE bytes=VALUES(bytes),sha256=VALUES(sha256),updated_at=CURRENT_TIMESTAMP",
          {std::to_string(id),std::to_string(part),std::to_string(bytes),sha256});
    query(c.db, "UPDATE videos SET updated_at=CURRENT_TIMESTAMP WHERE id=?", {std::to_string(id)});
    tx.commit();
}
Rows Repository::uploadParts(std::uint64_t id) {
    auto c = db_.acquire();
    return query(c.db, "SELECT part_number,bytes,sha256,updated_at FROM upload_parts WHERE video_id=? ORDER BY part_number", {std::to_string(id)});
}
std::optional<Row> Repository::reusableOriginal(std::uint64_t user, const std::string& sha256, std::uint64_t bytes, std::uint64_t excludeId) {
    if (sha256.empty()) return {};
    auto c = db_.acquire();
    auto rows = query(c.db, "SELECT id,original_key,content_sha256 FROM videos WHERE user_id=? AND content_sha256=? AND upload_bytes=? "
                            "AND id<>? AND original_key<>'' AND state IN ('QUEUED','PROCESSING','READY') "
                            "ORDER BY id LIMIT 1", {std::to_string(user),sha256,std::to_string(bytes),std::to_string(excludeId)});
    if (rows.empty()) return {};
    return rows.front();
}
std::optional<Row> Repository::createdRequest(std::uint64_t user, const std::string& key) {
    if (key.empty()) return {};
    auto c = db_.acquire();
    const auto rows = query(c.db, "SELECT * FROM videos WHERE user_id=? AND create_key=?", {std::to_string(user),key});
    if (rows.empty()) return {};
    return rows[0];
}
void Repository::forgetPart(std::uint64_t id, std::uint64_t part) {
    auto c = db_.acquire();
    query(c.db, "DELETE FROM upload_parts WHERE video_id=? AND part_number=?", {std::to_string(id),std::to_string(part)});
}
Rows Repository::expiredUploads() {
    auto c = db_.acquire();
    return query(c.db, "SELECT id,user_id FROM videos WHERE upload_mode='chunks' AND state='UPLOADING' "
                       "AND updated_at < TIMESTAMPADD(DAY,-7,NOW()) ORDER BY id LIMIT 32");
}
Row Repository::ownedVideo(std::uint64_t user, std::uint64_t id) {
    auto row = findVideo(id);
    if (std::stoull(row.at("user_id")) != user) throw HttpError(404, "video not found");
    return row;
}
std::vector<Row> Repository::listVideos(std::uint64_t user) {
    auto c = db_.acquire();
    const auto uid = std::to_string(user);
    return query(c.db, "SELECT * FROM videos WHERE user_id=? ORDER BY created_at DESC,id DESC", {uid});
}
std::vector<Row> Repository::listPublicVideos() {
    auto c = db_.acquire();
    return query(c.db, "SELECT * FROM videos WHERE state='READY' AND visibility='PUBLIC' "
                       "ORDER BY created_at DESC,id DESC");
}
Rows Repository::feedCandidates(std::uint64_t limit) {
    auto c = db_.acquire();
    return query(c.db, std::string("WITH playable AS (SELECT ") + feedColumns +
        "  FROM videos v WHERE " + feedEligibility +
        "), scored AS (SELECT v.*, " + feedHeat + " AS heat FROM playable v"
        "), hot AS ("
        "  SELECT * FROM scored WHERE heat>0 ORDER BY heat DESC, created_at DESC, id DESC LIMIT ?"
        "), fresh AS ("
        "  SELECT * FROM playable ORDER BY created_at DESC, id DESC LIMIT ?"
        ") "
        "SELECT h.*, 1 AS is_hot FROM hot h "
        "UNION ALL SELECT v.*, " + feedHeat + " AS heat, 0 AS is_hot FROM fresh v "
        "ORDER BY is_hot DESC, CASE WHEN is_hot=1 THEN heat ELSE 0 END DESC, created_at DESC, id DESC",
        {std::to_string(limit), std::to_string(limit)});
}
Rows Repository::feedInteractions(std::uint64_t user, std::uint64_t limit) {
    auto c = db_.acquire();
    const auto id = std::to_string(user);
    return query(c.db, std::string(
        "WITH interactions AS (") + userInteractions + ") "
        "SELECT v.id, v.original_name, SUM(i.weight) AS weight "
        "FROM interactions i JOIN videos v ON v.id=i.video_id WHERE " + feedEligibility +
        " GROUP BY v.id, v.original_name ORDER BY MAX(i.created_at) DESC, v.id DESC LIMIT ?",
        {id, id, std::to_string(limit)});
}
Rows Repository::feedInterestCandidates(std::uint64_t user) {
    auto c = db_.acquire();
    const auto id = std::to_string(user);
    return query(c.db, std::string("SELECT ") + feedColumns + ", " + feedHeat +
        " AS heat FROM videos v WHERE " + feedEligibility +
        feedUnseen + " ORDER BY heat DESC, v.created_at DESC, v.id DESC", {id, id});
}
Rows Repository::feedItemCandidates(std::uint64_t user, std::uint64_t limit) {
    auto c = db_.acquire();
    const auto id = std::to_string(user);
    const bool precomputed = hasSimilarityTable(c.db, "item_similarity");
    const auto neighbors = precomputed ?
        std::string("neighbors AS (SELECT video_id AS source_id, neighbor_video_id AS neighbor_id, similarity FROM item_similarity)") :
        similarityCtes("video_id", "user_id", " WHERE a.entity_id IN (SELECT id FROM seeds)");
    return query(c.db, std::string("WITH interactions AS (") + userInteractions +
        "), seeds AS ("
        "  SELECT v.id, SUM(i.weight) AS weight FROM interactions i "
        "  JOIN videos v ON v.id=i.video_id WHERE " + feedEligibility +
        "  GROUP BY v.id ORDER BY MAX(i.created_at) DESC, v.id DESC LIMIT 50"
        "), " + neighbors + ", scores AS ("
        "  SELECT s.neighbor_id AS video_id, SUM(s.similarity*i.weight) AS cf_score "
        "  FROM seeds i JOIN neighbors s ON s.source_id=i.id GROUP BY s.neighbor_id"
        ") SELECT " + feedColumns + ", " + feedHeat + " AS heat, s.cf_score FROM scores s JOIN videos v ON v.id=s.video_id WHERE " +
        feedEligibility + feedUnseen + " ORDER BY s.cf_score DESC, v.created_at DESC, v.id DESC LIMIT ?",
        {id, id, id, id, std::to_string(limit)});
}
Rows Repository::feedUserCandidates(std::uint64_t user, std::uint64_t limit) {
    auto c = db_.acquire();
    const auto id = std::to_string(user);
    const bool precomputed = hasSimilarityTable(c.db, "user_similarity");
    const auto neighbors = precomputed ?
        std::string("neighbors AS (SELECT neighbor_user_id AS neighbor_id, similarity FROM user_similarity WHERE user_id=?)") :
        similarityCtes("user_id", "video_id", " WHERE a.entity_id=?");
    return query(c.db, "WITH " + neighbors + ", contributions AS ("
        "  SELECT l.video_id, s.similarity AS score FROM neighbors s "
        "  JOIN video_likes l ON l.user_id=s.neighbor_id"
        "  UNION ALL SELECT f.video_id, 2*s.similarity AS score FROM neighbors s "
        "  JOIN video_favorites f ON f.user_id=s.neighbor_id"
        "), scores AS ("
        "  SELECT video_id, SUM(score) AS cf_score FROM contributions GROUP BY video_id"
        ") SELECT " + feedColumns + ", " + feedHeat + " AS heat, s.cf_score FROM scores s JOIN videos v ON v.id=s.video_id WHERE " +
        feedEligibility + feedUnseen +
        " AND (EXISTS (SELECT 1 FROM video_likes l JOIN videos seed ON seed.id=l.video_id "
        "      WHERE l.user_id=? AND seed.state='READY' AND seed.visibility='PUBLIC' AND seed.manifest_key<>'') "
        " OR EXISTS (SELECT 1 FROM video_favorites f JOIN videos seed ON seed.id=f.video_id "
        "      WHERE f.user_id=? AND seed.state='READY' AND seed.visibility='PUBLIC' AND seed.manifest_key<>''))"
        " ORDER BY s.cf_score DESC, v.created_at DESC, v.id DESC LIMIT ?",
        {id, id, id, id, id, std::to_string(limit)});
}
void Repository::refreshSimilarities() {
    auto c = db_.acquire();
    const char* lockName = "CONCAT(LEFT(DATABASE(), 45), ':feed-cf-refresh')";
    const auto acquire = std::string("SELECT GET_LOCK(") + lockName + ", 0) AS acquired";
    if (query(c.db, acquire).at(0).at("acquired") != "1")
        throw DatabaseError("similarity refresh already running");
    const auto release = std::string("SELECT RELEASE_LOCK(") + lockName + ")";
    try {
        Transaction tx(c.db);
        rebuildSimilarity(c.db, "item_similarity", "video_id", "neighbor_video_id", "video_id", "user_id");
        rebuildSimilarity(c.db, "user_similarity", "user_id", "neighbor_user_id", "user_id", "video_id");
        tx.commit();
    } catch (...) {
        query(c.db, release);
        throw;
    }
    query(c.db, release);
}
void Repository::setVisibility(std::uint64_t user, std::uint64_t id, bool published) {
    auto c = db_.acquire();
    Transaction tx(c.db);
    const auto uid = std::to_string(user), vid = std::to_string(id);
    const auto rows = query(c.db, "SELECT user_id FROM videos WHERE id=? FOR UPDATE", {vid});
    if (rows.empty() || rows[0].at("user_id") != uid) throw HttpError(404, "video not found");
    query(c.db, "UPDATE videos SET visibility=? WHERE id=?", {published ? "PUBLIC" : "PRIVATE", vid});
    tx.commit();
}
void Repository::removeVideo(std::uint64_t user, std::uint64_t id) {
    auto c = db_.acquire();
    Transaction tx(c.db);
    const auto uid = std::to_string(user), vid = std::to_string(id);
    query(c.db, "SELECT id FROM users WHERE id=? FOR UPDATE", {uid});
    const auto rows = query(c.db, "SELECT user_id,state,upload_bytes FROM videos WHERE id=? FOR UPDATE", {vid});
    if (rows.empty() || rows[0].at("user_id") != uid) throw HttpError(404, "video not found");
    const auto state = rows[0].at("state");
    if (state == "QUEUED" || state == "PROCESSING")
        throw HttpError(409, "video is still processing; retry after it finishes");
    query(c.db, "DELETE FROM playback_grants WHERE video_id=?", {vid});
    query(c.db, "DELETE FROM video_likes WHERE video_id=?", {vid});
    query(c.db, "DELETE FROM video_favorites WHERE video_id=?", {vid});
    query(c.db, "DELETE FROM upload_parts WHERE video_id=?", {vid});
    query(c.db, "DELETE FROM jobs WHERE video_id=?", {vid});
    query(c.db, "DELETE FROM videos WHERE id=?", {vid});
    if (state != "CANCELLED")
        query(c.db, "UPDATE users SET reserved_bytes=reserved_bytes-? WHERE id=?", {rows[0].at("upload_bytes"),uid});
    tx.commit();
}
Row Repository::publicVideo(std::uint64_t id) {
    auto c = db_.acquire();
    const auto rows = query(c.db, "SELECT * FROM videos WHERE id=? AND state='READY' AND visibility='PUBLIC'", {std::to_string(id)});
    if (rows.empty()) throw HttpError(404, "video not found");
    return rows.front();
}
void Repository::addLike(std::uint64_t user, std::uint64_t id) {
    auto c = db_.acquire(); Transaction tx(c.db);
    const auto vid = std::to_string(id), uid = std::to_string(user);
    const auto video = query(c.db, "SELECT id FROM videos WHERE id=? AND state='READY' AND visibility='PUBLIC' FOR UPDATE", {vid});
    if (video.empty()) throw HttpError(404, "video not found");
    query(c.db, "INSERT IGNORE INTO video_likes(user_id,video_id) VALUES(?,?)", {uid,vid});
    tx.commit();
}
void Repository::removeLike(std::uint64_t user, std::uint64_t id) {
    auto c = db_.acquire();
    query(c.db, "DELETE FROM video_likes WHERE user_id=? AND video_id=?", {std::to_string(user),std::to_string(id)});
}
void Repository::addFavorite(std::uint64_t user, std::uint64_t id) {
    auto c = db_.acquire(); Transaction tx(c.db);
    const auto vid = std::to_string(id), uid = std::to_string(user);
    const auto video = query(c.db, "SELECT id FROM videos WHERE id=? AND state='READY' AND visibility='PUBLIC' FOR UPDATE", {vid});
    if (video.empty()) throw HttpError(404, "video not found");
    query(c.db, "INSERT IGNORE INTO video_favorites(user_id,video_id) VALUES(?,?)", {uid,vid});
    tx.commit();
}
void Repository::removeFavorite(std::uint64_t user, std::uint64_t id) {
    auto c = db_.acquire();
    query(c.db, "DELETE FROM video_favorites WHERE user_id=? AND video_id=?", {std::to_string(user),std::to_string(id)});
}
Row Repository::interaction(std::uint64_t user, std::uint64_t id) {
    auto c = db_.acquire();
    const auto vid = std::to_string(id), uid = std::to_string(user);
    const auto rows = query(c.db,
        "SELECT v.id AS video_id, "
        "EXISTS(SELECT 1 FROM video_likes l WHERE l.user_id=? AND l.video_id=v.id) AS liked, "
        "EXISTS(SELECT 1 FROM video_favorites f WHERE f.user_id=? AND f.video_id=v.id) AS favorited, "
        "(SELECT COUNT(*) FROM video_likes l2 WHERE l2.video_id=v.id) AS like_count, "
        "(SELECT COUNT(*) FROM video_favorites f2 WHERE f2.video_id=v.id) AS favorite_count "
        "FROM videos v WHERE v.id=? AND v.state='READY' AND v.visibility='PUBLIC'",
        {uid,uid,vid});
    if (rows.empty()) throw HttpError(404, "video not found");
    return rows.front();
}
Rows Repository::favoriteVideos(std::uint64_t user, std::uint64_t limit) {
    auto c = db_.acquire();
    const auto safeLimit = std::max<std::uint64_t>(1, std::min<std::uint64_t>(limit, 100));
    return query(c.db,
        "SELECT v.*, f.created_at AS favorited_at FROM video_favorites f "
        "JOIN videos v ON v.id=f.video_id "
        "WHERE f.user_id=? AND v.state='READY' AND v.visibility='PUBLIC' "
        "ORDER BY f.created_at DESC, f.video_id DESC LIMIT " + std::to_string(safeLimit),
        {std::to_string(user)});
}
void Repository::cancel(std::uint64_t user, std::uint64_t id) {
    auto c = db_.acquire(); Transaction tx(c.db);
    const auto uid = std::to_string(user), vid = std::to_string(id);
    query(c.db, "SELECT id FROM users WHERE id=? FOR UPDATE", {uid});
    const auto rows = query(c.db, "SELECT user_id,state,upload_bytes FROM videos WHERE id=? FOR UPDATE", {vid});
    if (rows.empty() || rows[0].at("user_id") != uid) throw HttpError(404, "video not found");
    const auto& row = rows[0];
    if (row.at("state") == "CANCELLED") { tx.commit(); return; }
    if (row.at("state") != "UPLOADING") throw HttpError(409, "only incomplete uploads can be cancelled");
    query(c.db, "UPDATE videos SET state='CANCELLED' WHERE id=?", {vid});
    query(c.db, "DELETE FROM upload_parts WHERE video_id=?", {vid});
    query(c.db, "UPDATE users SET reserved_bytes=reserved_bytes-? WHERE id=?", {row.at("upload_bytes"),uid});
    tx.commit();
}
void Repository::recover(unsigned maxAttempts) {
    auto c = db_.acquire();
    Transaction tx(c.db);
    const auto limit = std::to_string(maxAttempts);
    query(c.db, "UPDATE videos v JOIN jobs j ON j.video_id=v.id SET v.state=IF(j.attempt>=?,'FAILED','QUEUED'),"
        "v.error_text='Worker interrupted' WHERE j.state='RUNNING'", {limit});
    query(c.db, "UPDATE jobs SET state=IF(attempt>=?,'FAILED','QUEUED'),available_at=NOW(),error_text='Worker interrupted' WHERE state='RUNNING'", {limit});
    tx.commit();
}
std::optional<Job> Repository::claim() {
    auto c = db_.acquire();
    Transaction tx(c.db);
    auto rows = query(c.db, "SELECT id,video_id,attempt FROM jobs WHERE state='QUEUED' AND available_at<=NOW() ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED");
    if (rows.empty()) { tx.commit(); return {}; }
    const auto& r = rows.front();
    Job job{std::stoull(r.at("id")), std::stoull(r.at("video_id")), std::stoull(r.at("attempt")) + 1, {}};
    // Lock order is jobs -> videos in all Worker transactions.
    auto v = query(c.db, "SELECT original_key FROM videos WHERE id=? FOR UPDATE", {std::to_string(job.video)});
    job.original = v.at(0).at("original_key");
    query(c.db, "UPDATE jobs SET state='RUNNING',attempt=attempt+1,error_text='' WHERE id=?", {r.at("id")});
    query(c.db, "UPDATE videos SET state='PROCESSING',error_text='' WHERE id=?", {r.at("video_id")});
    tx.commit();
    return job;
}
void Repository::ready(const Job& j, const std::string& manifest, double duration, int width, int height) {
    auto c = db_.acquire();
    Transaction tx(c.db);
    auto rows = query(c.db, "SELECT state,attempt FROM jobs WHERE id=? FOR UPDATE", {std::to_string(j.id)});
    if (rows.at(0).at("state") != "RUNNING" || std::stoull(rows[0].at("attempt")) != j.attempt)
        throw std::runtime_error("stale job result");
    query(c.db, "UPDATE jobs SET state='DONE' WHERE id=?", {std::to_string(j.id)});
    query(c.db, "UPDATE videos SET state='READY',manifest_key=?,duration=?,width=?,height=?,error_text='' WHERE id=?",
          {manifest,std::to_string(duration),std::to_string(width),std::to_string(height),std::to_string(j.video)});
    tx.commit();
}
void Repository::failed(const Job& j, const std::string& message, bool retryable, unsigned maxAttempts, unsigned baseSeconds) {
    auto c = db_.acquire();
    Transaction tx(c.db);
    auto rows = query(c.db, "SELECT state,attempt FROM jobs WHERE id=? FOR UPDATE", {std::to_string(j.id)});
    if (rows.at(0).at("state") != "RUNNING" || std::stoull(rows[0].at("attempt")) != j.attempt)
        throw std::runtime_error("stale job failure");
    const auto error = message.substr(0, 900);
    const bool retry = canRetry(retryable,j.attempt,maxAttempts);
    const unsigned delay = retryDelay(j.attempt,baseSeconds);
    query(c.db, "UPDATE jobs SET state=?,error_text=?,available_at=TIMESTAMPADD(SECOND,?,NOW()) WHERE id=?",
        {retry ? "QUEUED" : "FAILED",error,std::to_string(delay),std::to_string(j.id)});
    query(c.db, "UPDATE videos SET state=?,error_text=? WHERE id=?",
        {retry ? "QUEUED" : "FAILED",error,std::to_string(j.video)});
    tx.commit();
}
}
