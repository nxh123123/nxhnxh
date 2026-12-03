#include "db/Database.h"
#include <array>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <type_traits>

namespace sv {
MysqlRuntime::MysqlRuntime() {
    if (mysql_library_init(0, nullptr, nullptr)) throw DatabaseError("mysql_library_init");
}
MysqlRuntime::~MysqlRuntime() { mysql_library_end(); }
MysqlThread::MysqlThread() {
    if (mysql_thread_init()) throw DatabaseError("mysql_thread_init");
}
MysqlThread::~MysqlThread() { mysql_thread_end(); }
Rows query(MYSQL* db, const std::string& sql, const std::vector<std::string>& values) {
    using Statement = std::unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)>;
    Statement s(mysql_stmt_init(db), mysql_stmt_close);
    if (!s) throw DatabaseError("mysql_stmt_init");
    auto check = [&](int code) {
        if (code) throw DatabaseError(mysql_stmt_error(s.get()));
    };
    check(mysql_stmt_prepare(s.get(), sql.data(), static_cast<unsigned long>(sql.size())));
    if (mysql_stmt_param_count(s.get()) != values.size()) throw DatabaseError("SQL arity");
    std::vector<MYSQL_BIND> bindings(values.size());
    std::vector<unsigned long> lengths(values.size());
    for (std::size_t i = 0; i < values.size(); ++i) {
        lengths[i] = static_cast<unsigned long>(values[i].size());
        bindings[i] = {};
        bindings[i].buffer_type = MYSQL_TYPE_STRING;
        bindings[i].buffer = const_cast<char*>(values[i].data());
        bindings[i].buffer_length = lengths[i];
        bindings[i].length = &lengths[i];
    }
    if (!values.empty()) check(mysql_stmt_bind_param(s.get(), bindings.data()));
    check(mysql_stmt_execute(s.get()));
    std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> meta(mysql_stmt_result_metadata(s.get()), mysql_free_result);
    if (!meta) return {};
    const auto count = mysql_num_fields(meta.get());
    auto fields = mysql_fetch_fields(meta.get());
    std::vector<std::array<char, 8192>> buffers(count);
    std::vector<MYSQL_BIND> output(count);
    std::vector<unsigned long> sizes(count);
    // MySQL 8 uses bool*, MariaDB-compatible headers may use char*.
    using NullFlag = std::remove_pointer_t<decltype(MYSQL_BIND{}.is_null)>;
    std::unique_ptr<NullFlag[]> nulls(new NullFlag[count]{});
    for (unsigned i = 0; i < count; ++i) {
        output[i] = {};
        output[i].buffer_type = MYSQL_TYPE_STRING;
        output[i].buffer = buffers[i].data();
        output[i].buffer_length = buffers[i].size();
        output[i].length = &sizes[i];
        output[i].is_null = &nulls[i];
    }
    check(mysql_stmt_bind_result(s.get(), output.data()));
    check(mysql_stmt_store_result(s.get()));
    Rows rows;
    for (;;) {
        const int code = mysql_stmt_fetch(s.get());
        if (code == MYSQL_NO_DATA) break;
        check(code); // Includes MYSQL_DATA_TRUNCATED: never silently truncate.
        Row row;
        for (unsigned i = 0; i < count; ++i)
            row[fields[i].name] = nulls[i] ? "" : std::string(buffers[i].data(), sizes[i]);
        rows.push_back(std::move(row));
    }
    return rows;
}
Transaction::Transaction(MYSQL* connection) : db(connection) {
    // MySQL 8.4 does not support START TRANSACTION through COM_STMT_PREPARE.
    // This is a fixed SQL command; all user values still use bound parameters.
    if (mysql_real_query(db, "START TRANSACTION", 17)) throw DatabaseError(mysql_error(db));
}
Transaction::~Transaction() { if (!done) mysql_rollback(db); }
void Transaction::commit() {
    if (mysql_commit(db)) throw DatabaseError(mysql_error(db));
    done = true;
}
Database::Database(const Config& config) : config_(config) {
    try { for (unsigned i = 0; i < config.mysqlPoolSize; ++i) free_.push_back(connect()); }
    catch (...) { for (auto db : free_) mysql_close(db); throw; }
}
Database::~Database() { for (auto db : free_) mysql_close(db); }
MYSQL* Database::connect() {
    MYSQL* db = mysql_init(nullptr);
    if (!db) throw DatabaseError("mysql_init");
    unsigned timeout = 5;
    mysql_options(db, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
    mysql_options(db, MYSQL_OPT_READ_TIMEOUT, &timeout);
    mysql_options(db, MYSQL_OPT_WRITE_TIMEOUT, &timeout);
    mysql_options(db, MYSQL_SET_CHARSET_NAME, "utf8mb4");
    if (!mysql_real_connect(db, config_.mysqlHost.c_str(), config_.mysqlUser.c_str(),
            config_.mysqlPassword.c_str(), config_.mysqlDatabase.c_str(), config_.mysqlPort, nullptr, 0)) {
        const std::string message = mysql_error(db);
        mysql_close(db);
        throw DatabaseError(message);
    }
    return db;
}
Database::Lease Database::acquire() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!cv_.wait_for(lock, std::chrono::seconds(5), [&] { return !free_.empty(); }))
        throw DatabaseError("database pool timeout");
    auto db = free_.back();
    free_.pop_back();
    lock.unlock();
    // A broken handle is returned too; the next caller can attempt reconnection.
    if (mysql_ping(db)) {
        try {
            auto replacement = connect();
            mysql_close(db);
            db = replacement;
        } catch (...) {
            std::lock_guard<std::mutex> guard(mutex_);
            free_.push_back(db);
            cv_.notify_one();
            throw;
        }
    }
    return Lease(this, db);
}
Database::Lease::~Lease() {
    mysql_rollback(db);
    std::lock_guard<std::mutex> lock(pool->mutex_);
    pool->free_.push_back(db);
    pool->cv_.notify_one();
}
}
