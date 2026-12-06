#include "dtn_edge/network_manager.hpp"
#include "dtn_edge/message_manager.hpp"

#include <sys/socket.h>
#include <sys/time.h>
#include <netdb.h>
#include <unistd.h>

#include <cstring>
#include <iostream>
#include <stdexcept>

NetworkManager::NetworkManager(
    std::string host,
    int port,
    int timeout_seconds
)
    : host_(host),
      port_(port),
      timeout_seconds_(timeout_seconds)
{
    if (port_ < 1 || port_ > 65535) {
        throw std::invalid_argument("Port TCP invalide");
    }

    if (timeout_seconds_ <= 0) {
        throw std::invalid_argument("Timeout invalide");
    }
}

bool NetworkManager::send_and_wait_ack(const Message& message)
{
    // 1. Resoudre l'adresse du serveur
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* results = nullptr;
    std::string port_string = std::to_string(port_);

    int status = getaddrinfo(
        host_.c_str(),
        port_string.c_str(),
        &hints,
        &results
    );

    if (status != 0) {
        std::cerr << "Erreur adresse serveur : "
                  << gai_strerror(status) << std::endl;
        return false;
    }

    // 2. Se connecter au serveur
    int sock = -1;

    for (addrinfo* p = results; p != nullptr; p = p->ai_next) {
        sock = socket(p->ai_family, p->ai_socktype, p->ai_protocol);

        if (sock == -1) {
            continue;
        }

        if (connect(sock, p->ai_addr, p->ai_addrlen) == 0) {
            break;
        }

        close(sock);
        sock = -1;
    }

    freeaddrinfo(results);

    if (sock == -1) {
        std::cerr << "Connexion TCP impossible" << std::endl;
        return false;
    }

    // 3. Configurer le timeout de reception
    timeval timeout{};
    timeout.tv_sec = timeout_seconds_;
    timeout.tv_usec = 0;

    setsockopt(
        sock,
        SOL_SOCKET,
        SO_RCVTIMEO,
        &timeout,
        sizeof(timeout)
    );

    // 4. Convertir le message en JSON
    std::string data = MessageManager::to_json(message) + "\n";

    // 5. Envoyer toutes les donnees
    std::size_t total_sent = 0;

    while (total_sent < data.size()) {
        ssize_t sent = send(
            sock,
            data.data() + total_sent,
            data.size() - total_sent,
            MSG_NOSIGNAL
        );

        if (sent <= 0) {
            std::cerr << "Erreur envoi TCP" << std::endl;
            close(sock);
            return false;
        }

        total_sent += static_cast<std::size_t>(sent);
    }

    // 6. Lire la reponse jusqu'au retour a la ligne
    std::string response;
    char buffer[128];
    bool newline_found = false;

    while (response.size() < 256) {
        ssize_t received = recv(sock, buffer, sizeof(buffer), 0);

        if (received <= 0) {
            break;
        }

        for (ssize_t i = 0; i < received; ++i) {
            if (buffer[i] == '\n') {
                newline_found = true;
                break;
            }

            response += buffer[i];
        }

        if (newline_found) {
            break;
        }
    }

    close(sock);

    // 7. Verifier l'ACK et son identifiant
    const std::string expected_ack = "ACK " + message.id;

    if (newline_found && response == expected_ack) {
        std::cout << "ACK confirme pour le message : "
                  << message.id << std::endl;
        return true;
    }

    std::cerr << "ACK absent ou identifiant incorrect pour : "
              << message.id << std::endl;

    return false;
}