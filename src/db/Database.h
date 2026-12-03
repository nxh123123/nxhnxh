#pragma once
#include "config/Config.h"
#include <mysql/mysql.h>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <stdexcept>

namespace sv {
struct DatabaseError : std::runtime_error { using std::runtime_error::runtime_error; };
struct MysqlRuntime {
    MysqlRuntime();
    ~MysqlRuntime();
};
struct MysqlThread {
    MysqlThread();
    ~MysqlThread();
};
using Row = std::map<std::string, std::string>;
using Rows = std::vector<Row>;
Rows query(MYSQL* db, const std::string& sql, const std::vector<std::string>& values = {});
struct Transaction {
    MYSQL* db;
    bool done = false;
    explicit Transaction(MYSQL* connection);
    ~Transaction();
    void commit();
};
class Database {
public:
    struct Lease {
        Database* pool;
        MYSQL* db;
        Lease(Database* p, MYSQL* d) : pool(p), db(d) {}
        ~Lease();
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
    };
    explicit Database(const Config& config);
    ~Database();
    Lease acquire();
private:
    MYSQL* connect();
    Config config_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<MYSQL*> free_;
};
}
