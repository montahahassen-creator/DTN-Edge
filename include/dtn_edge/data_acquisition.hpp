#pragma once

#include <atomic>
#include <functional>
#include <string>

class DataAcquisition {
public:
    // Handler for a protocol v2 command line (starting with "DTN/2 ").
    // It receives the whole line and returns the whole response line.
    using CommandHandler = std::function<std::string(const std::string&)>;

    // callback: protocol v1 payload handler (raw line, replies OK/ERROR).
    // command_handler: optional protocol v2 dispatcher (submit/status/health/...).
    DataAcquisition(
        std::string socket_path,
        std::function<bool(const std::string&)> callback,
        CommandHandler command_handler = {}
    );

    void run();

    // Demande l'arret du serveur et debloque accept()/recv() si necessaire.
    void stop();

private:
    void handle_client(int client);

    std::string socket_path_;
    std::function<bool(const std::string&)> callback_;
    CommandHandler command_handler_;
    std::atomic<bool> stop_{false};
    std::atomic<int> server_fd_{-1};
    std::atomic<int> client_fd_{-1};
};
