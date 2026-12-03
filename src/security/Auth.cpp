#include "security/Auth.h"
#include "base/Util.h"
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <algorithm>
#include <array>

namespace sv {
namespace {
std::string hex(const unsigned char* data, std::size_t size) {
    const char digits[] = "0123456789abcdef";
    std::string result;
    for (std::size_t i = 0; i < size; ++i) { result += digits[data[i] >> 4]; result += digits[data[i] & 15]; }
    return result;
}
bool hexToken(const std::string& text) {
    if (text.size() != 64) return false;
    for (char c : text) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}
std::string randomHex(unsigned size) {
    std::array<unsigned char,32> bytes{};
    if (size > bytes.size() || RAND_bytes(bytes.data(), static_cast<int>(size)) != 1)
        throw std::runtime_error("secure random failed");
    return hex(bytes.data(), size);
}
std::string digest(const std::string& token) {
    std::array<unsigned char,SHA256_DIGEST_LENGTH> output{};
    SHA256(reinterpret_cast<const unsigned char*>(token.data()), token.size(), output.data());
    return hex(output.data(), output.size());
}
std::string derive(const std::string& password, const std::string& salt, int iterations) {
    std::array<unsigned char,32> output{};
    // Salt is the stored random hex string itself, consistently on both paths.
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
        reinterpret_cast<const unsigned char*>(salt.data()), static_cast<int>(salt.size()),
        iterations, EVP_sha256(), output.size(), output.data()) != 1) throw std::runtime_error("PBKDF2 failed");
    return hex(output.data(), output.size());
}
bool typedToken(const std::string& token, const char* prefix) {
    return token.rfind(prefix, 0) == 0 && hexToken(token.substr(2));
}
AuthTokens issueTokens(unsigned accessSeconds, unsigned refreshSeconds) {
    return {"a_" + randomHex(32), "r_" + randomHex(32),
            std::min(accessSeconds, refreshSeconds), refreshSeconds};
}
std::string sessionForRefresh(MYSQL* db, const std::string& refreshHash) {
    const auto rows = query(db, "SELECT session_hash FROM session_tokens WHERE refresh_hash=?", {refreshHash});
    return rows.empty() ? std::string{} : rows.front().at("session_hash");
}
void credentials(const std::string& name, const std::string& password) {
    if (name.size() < 3 || name.size() > 32 || password.size() < 8 || password.size() > 128)
        throw HttpError(400, "username 3..32 ASCII characters; password 8..128 bytes required");
    for (char c : name) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '_')) throw HttpError(400, "invalid username");
}
}
std::uint64_t Auth::registerUser(const std::string& username, const std::string& password) {
    credentials(username, password);
    const auto salt = randomHex(16), hash = derive(password, salt, 210000);
    auto c = db_.acquire();
    query(c.db, "INSERT IGNORE INTO users(name,salt,password_hash,iterations,quota_bytes) VALUES(?,?,?,210000,?)",
        {username,salt,hash,std::to_string(config_.userQuotaBytes)});
    if (query(c.db, "SELECT ROW_COUNT() AS n").at(0).at("n") != "1") throw HttpError(409, "username exists");
    return std::stoull(query(c.db, "SELECT LAST_INSERT_ID() AS id").at(0).at("id"));
}
AuthTokens Auth::login(const std::string& username, const std::string& password) {
    credentials(username, password);
    Row user;
    { auto c = db_.acquire();
      const auto rows = query(c.db, "SELECT id,salt,password_hash,iterations FROM users WHERE name=?", {username});
      if (!rows.empty()) user = rows.front(); }
    // Unknown users still pay the KDF cost; errors do not reveal which field was wrong.
    const auto salt = user.empty() ? std::string(32, '0') : user.at("salt");
    const int iterations = user.empty() ? 210000 : std::stoi(user.at("iterations"));
    if (iterations < 100000 || iterations > 1000000) throw std::runtime_error("invalid stored KDF cost");
    const auto hash = derive(password, salt, iterations);
    const auto expected = user.empty() ? std::string(64,'0') : user.at("password_hash");
    if (expected.size() != hash.size() || CRYPTO_memcmp(hash.data(), expected.data(), hash.size()) || user.empty())
        throw HttpError(401, "invalid credentials");
    const auto tokens = issueTokens(config_.accessSeconds, config_.sessionSeconds);
    const auto sessionHash = digest(randomHex(32));
    auto c = db_.acquire();
    Transaction tx(c.db);
    query(c.db, "INSERT INTO sessions(token_hash,user_id,expires_at) VALUES(?,?,TIMESTAMPADD(SECOND,?,NOW()))",
        {sessionHash,user.at("id"),std::to_string(tokens.refreshSeconds)});
    query(c.db, "INSERT INTO session_tokens(session_hash,access_hash,refresh_hash,access_expires_at) "
        "VALUES(?,?,?,TIMESTAMPADD(SECOND,?,NOW()))",
        {sessionHash,digest(tokens.accessToken),digest(tokens.refreshToken),std::to_string(tokens.accessSeconds)});
    tx.commit();
    return tokens;
}
AuthTokens Auth::refresh(const std::string& refreshToken) {
    if (!typedToken(refreshToken, "r_")) throw HttpError(401, "refresh token expired or invalid");
    const auto oldHash = digest(refreshToken);
    auto c = db_.acquire();
    const auto session = sessionForRefresh(c.db, oldHash);
    if (session.empty()) throw HttpError(401, "refresh token expired or invalid");

    Transaction tx(c.db);
    // Lock the parent session first, in the same order as logout and its cascading delete.
    const auto rows = query(c.db, "SELECT TIMESTAMPDIFF(SECOND,NOW(),expires_at) AS remaining "
        "FROM sessions WHERE token_hash=? AND expires_at>NOW() FOR UPDATE", {session});
    if (rows.empty()) throw HttpError(401, "refresh token expired or invalid");
    const auto tokens = issueTokens(config_.accessSeconds, std::stoul(rows.front().at("remaining")));
    query(c.db, "UPDATE session_tokens SET access_hash=?,refresh_hash=?,"
        "access_expires_at=TIMESTAMPADD(SECOND,?,NOW()) WHERE session_hash=? AND refresh_hash=?",
        {digest(tokens.accessToken),digest(tokens.refreshToken),std::to_string(tokens.accessSeconds),session,oldHash});
    if (query(c.db, "SELECT ROW_COUNT() AS n").at(0).at("n") != "1")
        throw HttpError(401, "refresh token expired or invalid");
    tx.commit();
    return tokens;
}
void Auth::logoutRefresh(const std::string& refreshToken) {
    if (!typedToken(refreshToken, "r_")) throw HttpError(401, "refresh token expired or invalid");
    const auto hash = digest(refreshToken);
    auto c = db_.acquire();
    const auto session = sessionForRefresh(c.db, hash);
    if (session.empty()) return; // Allow an already-completed logout to be retried.
    Transaction tx(c.db);
    query(c.db, "SELECT token_hash FROM sessions WHERE token_hash=? FOR UPDATE", {session});
    if (!query(c.db, "SELECT session_hash FROM session_tokens WHERE session_hash=? AND refresh_hash=? FOR UPDATE",
               {session,hash}).empty())
        query(c.db, "DELETE FROM sessions WHERE token_hash=?", {session});
    tx.commit();
}
Identity Auth::authenticate(const std::string& authorization) {
    if (authorization.rfind("Bearer ",0) != 0) throw HttpError(401, "Bearer token required");
    const auto token = authorization.substr(7);
    const bool access = typedToken(token, "a_");
    if (!access && !hexToken(token)) throw HttpError(401, "invalid access token");
    const auto hash = digest(token);
    auto c = db_.acquire();
    const auto rows = access
        ? query(c.db, "SELECT s.user_id,t.session_hash FROM session_tokens t JOIN sessions s "
            "ON s.token_hash=t.session_hash WHERE t.access_hash=? AND t.access_expires_at>NOW() AND s.expires_at>NOW()", {hash})
        : query(c.db, "SELECT user_id,token_hash AS session_hash FROM sessions WHERE token_hash=? AND expires_at>NOW()", {hash});
    if (rows.empty()) throw HttpError(401, "session expired or invalid");
    return {std::stoull(rows.front().at("user_id")),rows.front().at("session_hash")};
}
void Auth::logout(const Identity& identity) {
    auto c = db_.acquire(); query(c.db, "DELETE FROM sessions WHERE token_hash=?", {identity.sessionHash});
}
Row Auth::me(const Identity& identity) {
    auto c = db_.acquire();
    return query(c.db, "SELECT id,name,quota_bytes,reserved_bytes FROM users WHERE id=?", {std::to_string(identity.user)}).at(0);
}
std::string Auth::grant(const Identity& identity, std::uint64_t video) {
    const auto token = randomHex(32);
    auto c = db_.acquire();
    query(c.db, "INSERT INTO playback_grants(token_hash,session_hash,video_id,expires_at) VALUES(?,?,?,TIMESTAMPADD(SECOND,?,NOW()))",
        {digest(token),identity.sessionHash,std::to_string(video),std::to_string(config_.playbackSeconds)});
    return token;
}
void Auth::checkGrant(const std::string& token, std::uint64_t video) {
    if (!hexToken(token)) throw HttpError(401, "invalid playback ticket");
    auto c = db_.acquire();
    const auto rows = query(c.db, "SELECT g.video_id FROM playback_grants g JOIN sessions s ON s.token_hash=g.session_hash "
        "WHERE g.token_hash=? AND g.video_id=? AND g.expires_at>NOW() AND s.expires_at>NOW()",
        {digest(token),std::to_string(video)});
    if (rows.empty()) throw HttpError(401, "playback ticket expired or revoked");
}
}
