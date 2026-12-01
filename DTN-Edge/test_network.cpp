#include "network_manager.hpp"

#include <iostream>
#include <thread>
#include <string>
#include <cstring>

#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

int main()
{
    // 1. Creer le serveur TCP
    int server = socket(AF_INET, SOCK_STREAM, 0);

    if (server == -1) {
        std::cerr << "Erreur creation serveur" << std::endl;
        return 1;
    }

    int opt = 1;
    setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(5000);

    if (bind(server, (sockaddr*)&address, sizeof(address)) == -1) {
        std::cerr << "Erreur bind" << std::endl;
        close(server);
        return 1;
    }

    if (listen(server, 1) == -1) {
        std::cerr << "Erreur listen" << std::endl;
        close(server);
        return 1;
    }

    // 2. Demarrer le serveur dans un thread
    std::thread server_thread([&]() {

        int client = accept(server, nullptr, nullptr);

        if (client == -1) {
            return;
        }

        char buffer[1024];
        ssize_t n = recv(client, buffer, sizeof(buffer) - 1, 0);

        if (n > 0) {
            buffer[n] = '\0';

            std::cout << "Message recu par le serveur : "
                      << buffer << std::endl;

            send(client, "OK\n", 3, 0);
        }

        close(client);
    });

    // 3. Creer le Network Manager
    NetworkManager network("127.0.0.1", 5000);

    // 4. Envoyer un message JSON
    bool result = network.send_tcp(
        "{\"id\":\"123\",\"payload\":\"Test DTN Edge\"}"
    );

    server_thread.join();
    close(server);

    // 5. Verifier le resultat
    if (result) {
        std::cout << "\nTEST TCP : REUSSI !" << std::endl;
        return 0;
    }

    std::cout << "\nTEST TCP : ECHEC !" << std::endl;
    return 1;
}
