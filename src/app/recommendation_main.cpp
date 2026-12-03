#include "db/Repository.h"
#include <iostream>

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: sv-recommendation-refresh config/server.conf\n";
        return 2;
    }
    try {
        const auto config = sv::Config::load(argv[1]);
        sv::MysqlRuntime mysql;
        sv::MysqlThread mysqlThread;
        sv::Database database(config);
        sv::Repository(database).refreshSimilarities();
        std::cout << "ItemCF and UserCF similarity tables refreshed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
