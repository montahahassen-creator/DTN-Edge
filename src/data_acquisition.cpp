#include "dtn_edge/data_acquisition.hpp"

#include <sys/socket.h>
#include <sys/un.h>

#include <poll.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <utility>

namespace {

// Une ligne v2 (JSON) peut dépasser légèrement la charge utile maximale.
constexpr std::size_t kMaxLineSize = 2 * 1024 * 1024;

// Durée maximale d'inactivité d'un client avant abandon de la connexion.
constexpr std::chrono::milliseconds kClientIdleTimeout{5000};

// Période de réveil pour vérifier le drapeau d'arrêt.
constexpr int kPollIntervalMs = 200;

enum class LineStatus {
    Ok,
    Closed,
    Error,
    TooLarge,
    Stopped,
};

// Envoie toutes les donnees au client, meme si send() ecrit partiellement.
// MSG_NOSIGNAL evite de tuer le daemon si le client a ferme sa connexion.
bool send_all(int fd, const char* data, std::size_t length) {
    std::size_t sent = 0;

    while (sent < length) {
        ssize_t n = ::send(fd, data + sent, length - sent, MSG_NOSIGNAL);

        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }

        sent += static_cast<std::size_t>(n);
    }

    return true;
}

// Lit une ligne complète sans jamais bloquer indéfiniment :
//  - un client lent est abandonné après kClientIdleTimeout ;
//  - stop() (via shutdown) réveille recv() et interrompt la lecture.
LineStatus read_line(int fd, const std::atomic<bool>& stop, std::string& out) {
    out.clear();

    auto last_activity = std::chrono::steady_clock::now();

    while (!stop.load()) {
        pollfd pfd{fd, POLLIN, 0};
        const int rc = ::poll(&pfd, 1, kPollIntervalMs);

        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return LineStatus::Error;
        }

        if (rc == 0) {
            const auto idle = std::chrono::steady_clock::now() - last_activity;
            if (idle >= kClientIdleTimeout) {
                return LineStatus::Error;
            }
            continue;
        }

        if (pfd.revents & (POLLERR | POLLNVAL)) {
            return LineStatus::Error;
        }

        if (!(pfd.revents & POLLIN)) {
            // Read any pending bytes before reporting a half-close: a client
            // may send one line and then shut down its write side.
            if (pfd.revents & POLLHUP) {
                return LineStatus::Closed;
            }
            continue;
        }

        char buffer[4096];
        const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);

        if (n == 0) {
            return LineStatus::Closed;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return LineStatus::Error;
        }

        last_activity = std::chrono::steady_clock::now();

        for (ssize_t i = 0; i < n; ++i) {
            if (buffer[i] == '\n') {
                return LineStatus::Ok;
            }

            if (out.size() >= kMaxLineSize) {
                return LineStatus::TooLarge;
            }

            out.push_back(buffer[i]);
        }
    }

    return LineStatus::Stopped;
}

} // namespace

DataAcquisition::DataAcquisition(
    std::string socket_path,
    std::function<bool(const std::string&)> callback,
    CommandHandler command_handler
)
    : socket_path_(std::move(socket_path)),
      callback_(std::move(callback)),
      command_handler_(std::move(command_handler))
{
    if (!callback_) {
        throw std::invalid_argument("Callback invalide");
    }
}

void DataAcquisition::stop()
{
    stop_.store(true);

    // Fermer le socket d'ecoute debloque poll()/accept() dans run().
    const int server = server_fd_.exchange(-1);
    if (server >= 0) {
        ::shutdown(server, SHUT_RDWR);
        ::close(server);
    }

    // Debloquer un client en cours de lecture. On ne ferme pas ici :
    // run() reste proprietaire du descripteur et le ferme apres coup.
    const int client = client_fd_.load();
    if (client >= 0) {
        ::shutdown(client, SHUT_RDWR);
    }
}

void DataAcquisition::handle_client(int client)
{
    std::string line;
    const LineStatus status = read_line(client, stop_, line);

    if (status == LineStatus::Stopped || status == LineStatus::Closed) {
        return;
    }

    std::string reply;

    if (status == LineStatus::TooLarge) {
        reply = "ERROR\n";
    }
    else if (status == LineStatus::Error) {
        // Le canal n'est plus fiable : inutile d'essayer de repondre.
        return;
    }
    else if (command_handler_ && line.rfind("DTN/2 ", 0) == 0) {
        try {
            reply = command_handler_(line);
        }
        catch (const std::exception& e) {
            std::cerr << "Erreur commande v2 : " << e.what() << std::endl;
            reply = "DTN/2 {\"ok\":false,\"error\":\"internal\"}";
        }

        if (reply.empty() || reply.back() != '\n') {
            reply.push_back('\n');
        }
    }
    else if (!line.empty()) {
        std::cout << "Message recu : " << line << std::endl;

        bool saved = false;
        try {
            saved = callback_(line);
        }
        catch (const std::exception& e) {
            std::cerr << "Erreur traitement message : "
                      << e.what() << std::endl;
            saved = false;
        }

        reply = saved ? "OK\n" : "ERROR\n";
    }
    else {
        reply = "ERROR\n";
    }

    if (!stop_.load()) {
        send_all(client, reply.data(), reply.size());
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

    server_fd_.store(server);

    std::cout << "Data Acquisition : serveur demarre" << std::endl;

    while (!stop_.load()) {
        pollfd pfd{server, POLLIN, 0};
        const int rc = ::poll(&pfd, 1, kPollIntervalMs);

        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (stop_.load()) {
                break;
            }
            std::cerr << "Erreur poll()" << std::endl;
            continue;
        }

        if (rc == 0) {
            continue;
        }

        int client = accept(server, nullptr, nullptr);

        if (client == -1) {
            if (stop_.load()) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }

            std::cerr << "Erreur accept()" << std::endl;
            continue;
        }

        if (stop_.load()) {
            close(client);
            break;
        }

        client_fd_.store(client);
        handle_client(client);

        const int fd = client_fd_.exchange(-1);
        if (fd >= 0) {
            close(fd);
        }
    }

    // stop() a pu fermer le socket ; sinon on le ferme ici.
    const int fd = server_fd_.exchange(-1);
    if (fd >= 0) {
        close(fd);
    }
    unlink(socket_path_.c_str());
}
