#include "media/MediaWorker.h"
#include <iostream>
#include <csignal>

namespace { volatile std::sig_atomic_t stopping = 0; void stop(int) { stopping = 1; } }
int main(int argc, char** argv) {
    try {
        if (argc != 2) { std::cerr << "usage: sv-media-worker config/server.conf\n"; return 2; }
        std::signal(SIGINT, stop); std::signal(SIGTERM, stop); std::signal(SIGPIPE, SIG_IGN);
        const auto config = sv::Config::load(argv[1]);
        config.createLayout();
        sv::MysqlRuntime mysql;
        sv::MysqlThread mysqlThread;
        sv::Database database(config);
        sv::Repository repository(database);
        sv::MediaWorker worker(config, repository);
        worker.run(stopping);
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
