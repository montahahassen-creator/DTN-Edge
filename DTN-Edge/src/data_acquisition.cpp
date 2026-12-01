#include "data_acquisition.hpp"

#include <sys/socket.h>
#include <sys/un.h>

#include <unistd.h>

#include <iostream>
#include <cstring>
#include <cerrno>
#include <stdexcept>
#include <utility>

#define MAX_MESSAGE_SIZE (1024 * 1024)

DataAcquisition::DataAcquisition(
    std::string socket_path,
    std::function<bool(const std::string&)> callback
)
    : socket_path_(std::move(socket_path)),
      callback_(std::move(callback))
{
    if (!callback_) {
        throw std::invalid_argument("Callback invalide");
    }
}

void DataAcquisition::run()
{
    int server = socket(AF_UNIX, SOCK_STREAM, 0);

    if (server == -1) {
        throw std::runtime_error("Erreur creation socket");
    }

    sockaddr_un addr{};

    addr.sun_family = AF_UNIX;

    if (socket_path_.size() >= sizeof(addr.sun_path)) {
        close(server);
        throw std::runtime_error("Chemin socket trop long");
    }

    std::strncpy(
        addr.sun_path,
        socket_path_.c_str(),
        sizeof(addr.sun_path) - 1
    );

    unlink(socket_path_.c_str());

    if (bind(server, (sockaddr*)&addr, sizeof(addr)) == -1) {
        close(server);
        throw std::runtime_error("Erreur bind()");
    }

    if (listen(server, 8) == -1) {
        close(server);
        unlink(socket_path_.c_str());
        throw std::runtime_error("Erreur listen()");
    }

    std::cout << "Data Acquisition : serveur demarre"
              << std::endl;

    while (true) {

        int client = accept(server, nullptr, nullptr);

        if (client == -1) {
            if (errno == EINTR) {
                continue;
            }

            std::cerr << "Erreur accept()" << std::endl;
            continue;
        }

        char buf[4096];
        std::string payload;

        bool valid = true;
        bool finished = false;

        while (!finished) {

            ssize_t n = read(client, buf, sizeof(buf));

            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }

                valid = false;
                break;
            }

            if (n == 0) {
                valid = false;
                break;
            }

            for (ssize_t i = 0; i < n; i++) {

                if (buf[i] == '\n') {
                    finished = true;
                    break;
                }

                if (payload.size() >= MAX_MESSAGE_SIZE) {
                    valid = false;
                    finished = true;
                    break;
                }

                payload += buf[i];
            }
        }

        bool saved = false;

        if (valid && !payload.empty()) {

            std::cout << "Message recu : "
                      << payload << std::endl;

            try {
                saved = callback_(payload);
            }
            catch (const std::exception& e) {
                std::cerr << "Erreur traitement message : "
                          << e.what() << std::endl;
                saved = false;
            }
        }

        if (saved) {
            write(client, "OK\n", 3);
            std::cout << "Message traite avec succes"
                      << std::endl;
        }
        else {
            write(client, "ERR\n", 4);
            std::cout << "Echec traitement message"
                      << std::endl;
        }

        close(client);
    }

    close(server);
    unlink(socket_path_.c_str());
}