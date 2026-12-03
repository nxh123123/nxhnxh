#pragma once
#include "db/Database.h"
#include <cstdint>

namespace sv {
struct Identity { std::uint64_t user; std::string sessionHash; };
struct AuthTokens {
    std::string accessToken, refreshToken;
    unsigned accessSeconds, refreshSeconds;
};
class Auth {
public:
    Auth(Database& db, const Config& c) : db_(db), config_(c) {}
    std::uint64_t registerUser(const std::string& username, const std::string& password);
    AuthTokens login(const std::string& username, const std::string& password);
    AuthTokens refresh(const std::string& refreshToken);
    void logoutRefresh(const std::string& refreshToken);
    Identity authenticate(const std::string& authorization);
    void logout(const Identity& identity);
    Row me(const Identity& identity);
    std::string grant(const Identity& identity, std::uint64_t video);
    void checkGrant(const std::string& token, std::uint64_t video);
private:
    Database& db_;
    Config config_;
};
}
