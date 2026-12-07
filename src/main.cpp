#include "server/config.h"
#include "utils/logger.h"

#include <iostream>

namespace {

constexpr char kApplicationVersion[] = "0.1.0";

}  // namespace

int main() {
    const miniredis::server::ServerConfig config{};
    miniredis::utils::Logger logger;

    std::cout << "  __  __ _       _ ____          _     \n"
                 " |  \\/  (_)_ __ (_)  _ \\ ___  __| |__  \n"
                 " | |\\/| | | '_ \\| | |_) / _ \\/ _` / __| \n"
                 " | |  | | | | | | |  _ <  __/ (_| \\__ \\ \n"
                 " |_|  |_|_|_| |_|_|_| \\_\\___|\\__,_|___/ \n"
                 "MiniRedis - A persistent key-value database\n";
    std::cout << "Version: " << kApplicationVersion << '\n';

    logger.Initialize(config.log_level);

    std::cout << "Server port: " << config.port << '\n';
    logger.Info("MiniRedis started successfully.");
    return 0;
}
